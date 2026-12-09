use std::fs::{File, OpenOptions};
use std::os::fd::AsRawFd;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};

use serde_json::{Value, json};
use swampbox_core::config::{DaemonTuning, Paths};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::protocol::{Command, MAX_RPC_LINE_BYTES, RpcRequest, RpcResponse, ServerEvent};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::{Notify, broadcast};
use tracing::{debug, info, warn};

use crate::art::ArtCache;
use crate::audio;
use crate::engine::{BroadcastMsg, EngineController};

/// Run the Swampbox daemon until `SIGTERM`, `SIGINT`, or `bridge.quit`.
pub async fn run_daemon(paths: Paths, tuning: DaemonTuning) -> Result<()> {
    paths.ensure_dirs()?;
    let _lock = acquire_instance_lock(&paths.lock_path)?;

    if paths.socket_path.exists() {
        let _ = std::fs::remove_file(&paths.socket_path);
    }

    let listener = UnixListener::bind(&paths.socket_path)?;
    std::fs::set_permissions(&paths.socket_path, std::fs::Permissions::from_mode(0o600))?;

    let http = reqwest::Client::builder()
        .connect_timeout(std::time::Duration::from_secs(10))
        .pool_max_idle_per_host(4)
        .pool_idle_timeout(std::time::Duration::from_secs(30))
        .tcp_keepalive(std::time::Duration::from_secs(15))
        .build()
        .map_err(|e| SwampboxError::new(ErrorCode::Internal, format!("http client: {e}")))?;

    let (art_cache, art_handle) = ArtCache::start(
        paths.art_cache_dir.clone(),
        tuning.art_cache_max_bytes,
        tuning.art_fetch_concurrency,
        http.clone(),
    )
    .await?;

    let (events_tx, _) = broadcast::channel::<BroadcastMsg>(256);
    let engine = EngineController::new(paths.clone(), tuning, http, art_cache, events_tx.clone());
    if let Err(e) = engine.start().await {
        warn!("initial native engine start failed: {e}");
    }
    let watchdog = engine.spawn_watchdog();
    let hypr_watcher = spawn_hypr_reload_watcher(events_tx.clone());

    let shutdown = Arc::new(Notify::new());
    let sock_display = paths.socket_path.display().to_string();
    info!(
        "swampbox daemon listening on {sock_display} (art cache at {})",
        engine.art_cache().base_url()
    );

    let mut sigterm = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::terminate())?;
    let mut sigint = tokio::signal::unix::signal(tokio::signal::unix::SignalKind::interrupt())?;

    loop {
        tokio::select! {
            accept_res = listener.accept() => {
                match accept_res {
                    Ok((stream, _)) => {
                        let eng = engine.clone();
                        let rx = events_tx.subscribe();
                        let sd = Arc::clone(&shutdown);
                        tokio::spawn(async move {
                            if let Err(e) = handle_client(stream, eng, rx, sd).await {
                                debug!("client disconnected: {e}");
                            }
                        });
                    }
                    Err(e) => warn!("unix accept error: {e}"),
                }
            }
            () = shutdown.notified() => {
                info!("bridge.quit requested — shutting down");
                break;
            }
            _ = sigterm.recv() => {
                info!("received SIGTERM — shutting down");
                break;
            }
            _ = sigint.recv() => {
                info!("received SIGINT — shutting down");
                break;
            }
        }
    }

    watchdog.abort();
    hypr_watcher.abort();
    art_handle.abort();
    let _ = engine.stop().await;
    let _ = std::fs::remove_file(&paths.socket_path);
    Ok(())
}

async fn handle_client(
    stream: UnixStream,
    engine: EngineController,
    mut events_rx: broadcast::Receiver<BroadcastMsg>,
    shutdown: Arc<Notify>,
) -> std::io::Result<()> {
    let (reader, mut writer) = stream.into_split();
    let (out_tx, mut out_rx) = tokio::sync::mpsc::channel::<String>(128);

    // Writer task: drops slow clients if channel backs up instead of stalling the daemon.
    let writer_task = tokio::spawn(async move {
        while let Some(line) = out_rx.recv().await {
            if writer.write_all(line.as_bytes()).await.is_err()
                || writer.write_all(b"\n").await.is_err()
                || writer.flush().await.is_err()
            {
                break;
            }
        }
    });

    // Event forwarder task
    let viz_subscribed = Arc::new(AtomicBool::new(false));
    let evt_viz = Arc::clone(&viz_subscribed);
    let evt_tx = out_tx.clone();
    let event_task = tokio::spawn(async move {
        loop {
            match events_rx.recv().await {
                Ok(msg) => {
                    if msg.event == "visualizer" && !evt_viz.load(Ordering::Relaxed) {
                        continue;
                    }
                    let frame = ServerEvent::new(msg.event, msg.data);
                    if let Ok(line) = serde_json::to_string(&frame)
                        && evt_tx.try_send(line).is_err()
                    {
                        debug!("dropping slow event subscriber");
                        break;
                    }
                }
                Err(broadcast::error::RecvError::Lagged(n)) => {
                    debug!("subscriber lagged by {n} events");
                }
                Err(broadcast::error::RecvError::Closed) => break,
            }
        }
    });

    let mut lines = BufReader::new(reader).lines();
    while let Ok(Some(line)) = lines.next_line().await {
        if line.len() > MAX_RPC_LINE_BYTES {
            let err = SwampboxError::bad_args("request exceeds 1 MiB limit");
            let resp = RpcResponse::err(0, &err);
            if let Ok(text) = serde_json::to_string(&resp) {
                let _ = out_tx.send(text).await;
            }
            continue;
        }
        let trimmed = line.trim();
        if trimmed.is_empty() {
            continue;
        }

        let req: RpcRequest = match serde_json::from_str(trimmed) {
            Ok(r) => r,
            Err(e) => {
                let err = SwampboxError::bad_args(format!("invalid json: {e}"));
                let resp = RpcResponse::err(0, &err);
                if let Ok(text) = serde_json::to_string(&resp) {
                    let _ = out_tx.send(text).await;
                }
                continue;
            }
        };

        let eng = engine.clone();
        let tx = out_tx.clone();
        let sd = Arc::clone(&shutdown);
        let viz = Arc::clone(&viz_subscribed);
        tokio::spawn(async move {
            let resp = match dispatch_request(&req, &eng, &sd, &viz).await {
                Ok(data) => RpcResponse::ok(req.id, data),
                Err(err) => RpcResponse::err(req.id, &err),
            };
            if let Ok(text) = serde_json::to_string(&resp) {
                let _ = tx.send(text).await;
            }
        });
    }

    if viz_subscribed.swap(false, Ordering::AcqRel) {
        engine.remove_visualizer_subscriber();
    }
    event_task.abort();
    drop(out_tx);
    let _ = writer_task.await;
    Ok(())
}

async fn dispatch_request(
    req: &RpcRequest,
    engine: &EngineController,
    shutdown: &Arc<Notify>,
    viz_subscribed: &AtomicBool,
) -> Result<Value> {
    let cmd = Command::parse(&req.op, &req.args)?;

    match cmd {
        Command::Hello => Ok(engine.hello_payload().await),
        Command::UiAttach => Ok(json!({ "attached": true })),
        Command::BridgeQuit => {
            shutdown.notify_one();
            Ok(json!({ "quitting": true }))
        }
        Command::EngineStart => Ok(serde_json::to_value(engine.start().await?)?),
        Command::EngineStop => {
            engine.stop().await?;
            Ok(json!({ "stopped": true }))
        }
        Command::EngineRestart => Ok(serde_json::to_value(engine.restart().await?)?),
        Command::EngineVersion => Ok(engine.engine_version()),
        Command::SigninBegin => {
            engine.begin_signin().await?;
            Ok(json!({ "started": true }))
        }
        Command::SigninCancel => {
            engine.cancel_signin().await?;
            Ok(json!({ "cancelled": true }))
        }
        Command::AccountSwitch => engine.switch_brand_account().await,
        Command::AccountList => Ok(json!({ "accounts": engine.list_accounts().await? })),
        Command::AccountSelect { page_id } => {
            Ok(serde_json::to_value(engine.select_account(page_id).await?)?)
        }
        Command::Signout => {
            engine.signout().await?;
            Ok(json!({ "signedOut": true }))
        }
        Command::Art { url } => {
            let path = engine.art_cache().fetch_to_disk(&url).await?;
            Ok(json!({
                "path": path.display().to_string(),
                "url": format!("file://{}", path.display()),
            }))
        }
        Command::CacheClear => Ok(json!({ "removed": engine.art_cache().clear().await? })),
        Command::ProfileErase => {
            engine.erase_profile().await?;
            Ok(json!({ "erased": true }))
        }
        Command::StartSet { config } => {
            engine.set_start_config(config).await;
            Ok(json!({ "saved": true }))
        }
        Command::AudioMove { sink } => {
            let moved = audio::move_engine_streams(engine.current_pid(), &sink).await?;
            Ok(json!({ "moved": moved, "sink": sink }))
        }
        Command::VisualizerSubscribe { enabled } => {
            let prev = viz_subscribed.swap(enabled, Ordering::AcqRel);
            if enabled && !prev {
                engine.add_visualizer_subscriber();
            } else if !enabled && prev {
                engine.remove_visualizer_subscriber();
            }
            Ok(json!({ "subscribed": enabled }))
        }
        other => engine.execute(other).await,
    }
}

fn find_hypr_socket2() -> Option<std::path::PathBuf> {
    let runtime = std::env::var_os("XDG_RUNTIME_DIR").map_or_else(
        || {
            #[allow(unsafe_code)]
            let uid = unsafe { libc::getuid() };
            std::path::PathBuf::from(format!("/run/user/{uid}"))
        },
        std::path::PathBuf::from,
    );
    let hypr_dir = runtime.join("hypr");
    if let Ok(sig) = std::env::var("HYPRLAND_INSTANCE_SIGNATURE")
        && !sig.is_empty()
    {
        let p = hypr_dir.join(sig).join(".socket2.sock");
        if p.exists() {
            return Some(p);
        }
    }
    let entries = std::fs::read_dir(&hypr_dir).ok()?;
    let mut best: Option<(std::time::SystemTime, std::path::PathBuf)> = None;
    for entry in entries.flatten() {
        let sock = entry.path().join(".socket2.sock");
        if let Ok(meta) = std::fs::metadata(&sock) {
            let mtime = meta.modified().unwrap_or(std::time::UNIX_EPOCH);
            if best.as_ref().is_none_or(|(t, _)| mtime > *t) {
                best = Some((mtime, sock));
            }
        }
    }
    best.map(|(_, p)| p)
}

fn spawn_hypr_reload_watcher(
    events_tx: broadcast::Sender<BroadcastMsg>,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        loop {
            let Some(sock) = find_hypr_socket2() else {
                tokio::time::sleep(std::time::Duration::from_secs(5)).await;
                continue;
            };
            match UnixStream::connect(&sock).await {
                Ok(stream) => {
                    let mut lines = BufReader::new(stream).lines();
                    while let Ok(Some(line)) = lines.next_line().await {
                        if line.starts_with("configreloaded>>") {
                            let _ = events_tx.send(BroadcastMsg {
                                event: "hypr.reloaded".to_string(),
                                data: json!({}),
                            });
                        }
                    }
                }
                Err(e) => {
                    debug!("hypr socket2 connect failed: {e}");
                }
            }
            tokio::time::sleep(std::time::Duration::from_secs(2)).await;
        }
    })
}

fn acquire_instance_lock(lock_path: &Path) -> Result<File> {
    let file = OpenOptions::new()
        .create(true)
        .read(true)
        .write(true)
        .truncate(false)
        .open(lock_path)?;

    #[allow(unsafe_code)]
    // SAFETY: flock on an open File owned by this process.
    let rc = unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) };
    if rc != 0 {
        return Err(SwampboxError::new(
            ErrorCode::EngineBusy,
            "another swampbox daemon instance is already running",
        ));
    }
    Ok(file)
}
