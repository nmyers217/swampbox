use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::UnixStream;
use std::process::{Command, ExitCode, Stdio};

use log::{LevelFilter, Log, Metadata, Record};
use serde_json::{Value, json};
use swampbox_core::config::{DaemonTuning, Paths};
use swampbox_core::{PLUGIN_ID, VERSION};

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

struct StderrLogger;

impl Log for StderrLogger {
    fn enabled(&self, metadata: &Metadata<'_>) -> bool {
        metadata.level() <= log::max_level()
    }
    fn log(&self, record: &Record<'_>) {
        if self.enabled(record.metadata()) {
            eprintln!("{} {}: {}", record.level(), record.target(), record.args());
        }
    }
    fn flush(&self) {}
}

fn init_logger() {
    static LOGGER: StderrLogger = StderrLogger;
    let lower = std::env::var("RUST_LOG")
        .unwrap_or_default()
        .to_ascii_lowercase();
    let filter = if lower.contains("trace") {
        LevelFilter::Trace
    } else if lower.contains("debug") {
        LevelFilter::Debug
    } else if lower.contains("warn") {
        LevelFilter::Warn
    } else if lower.contains("error") {
        LevelFilter::Error
    } else {
        LevelFilter::Info
    };
    let _ = log::set_logger(&LOGGER);
    log::set_max_level(filter);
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

    let args: Vec<String> = std::env::args().skip(1).collect();
    let Some(cmd) = args.first().map(String::as_str) else {
        eprintln!("swampbox: {USAGE}");
        return ExitCode::FAILURE;
    };
    match cmd {
        "-V" | "--version" => {
            println!("swampbox {VERSION}");
            return ExitCode::SUCCESS;
        }
        "-h" | "--help" | "help" => {
            println!("{USAGE}");
            return ExitCode::SUCCESS;
        }
        _ => {}
    }

    init_logger();
    let paths = Paths::from_env();
    match run(cmd, &args[1..], paths) {
        Ok(()) => ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("swampbox: {msg}");
            ExitCode::FAILURE
        }
    }
}

fn run(cmd: &str, rest: &[String], paths: Paths) -> Result<(), String> {
    match cmd {
        "daemon" => {
            let rt = tokio::runtime::Builder::new_current_thread()
                .max_blocking_threads(16)
                .thread_keep_alive(std::time::Duration::from_secs(15))
                .enable_all()
                .build()
                .map_err(|e| format!("failed to start runtime: {e}"))?;
            rt.block_on(swampbox_daemon::run_daemon(paths, DaemonTuning::from_env()))
                .map_err(|e| e.to_string())
        }
        "toggle" | "open" | "close" => shell_ipc(cmd),
        "play-pause" | "next" | "prev" => {
            let action = match cmd {
                "play-pause" => "toggle",
                "next" => "next",
                _ => "previous",
            };
            rpc_call(&paths, "transport", &json!({ "action": action })).map(|_| ())
        }
        "like" => {
            let hello = rpc_call(&paths, "hello", &json!({}))?;
            let vid = require_video_id(&hello)?;
            let next = if ptr_str(&hello, "/data/player/like", "INDIFFERENT") == "LIKE" {
                "INDIFFERENT"
            } else {
                "LIKE"
            };
            rpc_call(&paths, "like", &json!({ "videoId": vid, "status": next })).map(|_| ())
        }
        "volume" => {
            let level = rest.first().ok_or("usage: swampbox volume <0-100|+N|-N>")?;
            let target: i64 = if level.starts_with(['+', '-']) {
                let hello = rpc_call(&paths, "hello", &json!({}))?;
                let cur = hello
                    .pointer("/data/player/volume")
                    .and_then(Value::as_i64)
                    .unwrap_or(50);
                cur + level.parse::<i64>().map_err(|_| "invalid volume delta")?
            } else {
                level.parse().map_err(|_| "invalid volume percent")?
            };
            rpc_call(&paths, "volume", &json!({ "level": target.clamp(0, 100) })).map(|_| ())
        }
        "status" => {
            let hello = rpc_call(&paths, "hello", &json!({}))?;
            let eng = ptr_str(&hello, "/data/engine/status", "unknown");
            let acct = if hello
                .pointer("/data/account/signedIn")
                .and_then(Value::as_bool)
                .unwrap_or(false)
            {
                "signed in"
            } else {
                "signed out"
            };
            let pstate = ptr_str(&hello, "/data/player/state", "idle");
            let title = ptr_str(&hello, "/data/player/title", "");
            let artist = ptr_str(&hello, "/data/player/artist", "");
            if title.is_empty() {
                println!("engine {eng} · {acct} · {pstate}");
            } else {
                println!("engine {eng} · {acct} · {pstate}: {title} — {artist}");
            }
            Ok(())
        }
        "quit" => rpc_call(&paths, "bridge.quit", &json!({})).map(|_| ()),
        "call" => {
            let op = rest.first().ok_or("usage: swampbox call <op> [json]")?;
            let raw = rest.get(1).map_or("{}", String::as_str);
            let parsed: Value =
                serde_json::from_str(raw).map_err(|e| format!("invalid JSON args: {e}"))?;
            print_json(&rpc_call(&paths, op, &parsed)?)
        }
        "events" => stream_events(&paths),
        "audio-move" => {
            let sink = rest.first().ok_or("usage: swampbox audio-move <sink>")?;
            print_json(&rpc_call(&paths, "audio.move", &json!({ "sink": sink }))?)
        }
        "offline" => run_offline(rest, &paths),
        "uninstall" => {
            run_uninstall(&paths);
            Ok(())
        }
        other => Err(format!("unknown command: {other}\n\n{USAGE}")),
    }
}

fn run_offline(args: &[String], paths: &Paths) -> Result<(), String> {
    match args.first().map_or("status", String::as_str) {
        "status" => print_json(&rpc_call(paths, "offline.status", &json!({}))?),
        "pin-current" => {
            let hello = rpc_call(paths, "hello", &json!({}))?;
            let vid = require_video_id(&hello)?;
            print_json(&rpc_call(paths, "offline.pin", &json!({ "videoId": vid }))?)
        }
        "pin-liked" => print_json(&rpc_call(
            paths,
            "offline.pin",
            &json!({ "collectionId": "liked", "kind": "liked", "title": "Liked Songs" }),
        )?),
        "play" => {
            let mut out = serde_json::Map::new();
            let mut i = 1;
            while i < args.len() {
                match args[i].as_str() {
                    "--shuffle" => {
                        out.insert("shuffle".into(), Value::Bool(true));
                    }
                    "--collection" => {
                        i += 1;
                        let val = args.get(i).ok_or("--collection requires a value")?;
                        out.insert("collectionId".into(), Value::String(val.clone()));
                    }
                    other => {
                        if let Some(val) = other.strip_prefix("--collection=") {
                            out.insert("collectionId".into(), Value::String(val.to_string()));
                        } else {
                            return Err(format!("unknown offline play option: {other}"));
                        }
                    }
                }
                i += 1;
            }
            print_json(&rpc_call(paths, "offline.play", &Value::Object(out))?)
        }
        "clear" => print_json(&rpc_call(paths, "offline.clear", &json!({}))?),
        other => Err(format!(
            "unknown offline subcommand: {other} (expected status|pin-current|pin-liked|play|clear)"
        )),
    }
}

fn ptr_str<'a>(val: &'a Value, path: &str, default: &'a str) -> &'a str {
    val.pointer(path).and_then(Value::as_str).unwrap_or(default)
}

fn require_video_id(hello: &Value) -> Result<&str, String> {
    let vid = ptr_str(hello, "/data/player/videoId", "");
    if vid.is_empty() {
        Err("no track loaded".into())
    } else {
        Ok(vid)
    }
}

fn print_json(val: &Value) -> Result<(), String> {
    let pretty = serde_json::to_string_pretty(val).map_err(|e| e.to_string())?;
    let mut out = std::io::stdout().lock();
    if let Err(e) = writeln!(out, "{pretty}")
        && e.kind() != std::io::ErrorKind::BrokenPipe
    {
        return Err(e.to_string());
    }
    Ok(())
}

fn run_uninstall(paths: &Paths) {
    let _ = rpc_call(paths, "bridge.quit", &json!({}));
    for action in ["stop", "reset-failed"] {
        let _ = Command::new("systemctl")
            .args(["--user", action, "ogremagi-swampbox-engine"])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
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
}

fn rpc_call(paths: &Paths, op: &str, args: &Value) -> Result<Value, String> {
    let mut stream = UnixStream::connect(&paths.socket_path)
        .map_err(|e| format!("cannot connect to {}: {e}", paths.socket_path.display()))?;

    let req = json!({ "id": 1, "op": op, "args": args });
    let mut line = serde_json::to_string(&req).map_err(|e| e.to_string())?;
    line.push('\n');
    stream
        .write_all(line.as_bytes())
        .map_err(|e| e.to_string())?;
    stream.flush().map_err(|e| e.to_string())?;

    for line in BufReader::new(stream).lines() {
        let resp_line = line.map_err(|e| e.to_string())?;
        let val: Value = serde_json::from_str(&resp_line).map_err(|e| e.to_string())?;
        if val.get("id").and_then(Value::as_u64) == Some(1) {
            return Ok(val);
        }
    }
    Err("daemon closed socket before replying".into())
}

fn stream_events(paths: &Paths) -> Result<(), String> {
    let stream = UnixStream::connect(&paths.socket_path)
        .map_err(|e| format!("cannot connect to {}: {e}", paths.socket_path.display()))?;
    for line in BufReader::new(stream).lines() {
        println!("{}", line.map_err(|e| e.to_string())?);
    }
    Ok(())
}

fn shell_ipc(action: &str) -> Result<(), String> {
    let status = Command::new("/usr/share/omarchy/bin/omarchy-shell")
        .args([PLUGIN_ID, action])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::piped())
        .status()
        .map_err(|e| format!("omarchy-shell failed: {e}"))?;

    if status.success() {
        Ok(())
    } else {
        Err(format!("omarchy-shell exited with {status}"))
    }
}
