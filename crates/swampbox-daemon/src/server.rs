use std::fs::{File, OpenOptions};
use std::os::fd::AsRawFd;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};

use log::{debug, info, warn};
use serde_json::{Value, json};
use swampbox_core::config::{DaemonTuning, Paths};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::protocol::{
    JsonObj, MAX_RPC_LINE_BYTES, RpcRequest, ServerEvent, as_obj, opt_bool, rpc_err, rpc_ok,
};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::{Notify, broadcast, mpsc};

use crate::art::ArtCache;
use crate::engine::EngineController;

/// Run the Swampbox daemon until `SIGTERM`, `SIGINT`, or `bridge.quit`.
pub async fn run_daemon(paths: Paths, tuning: DaemonTuning) -> Result<()> {
    paths.ensure_dirs()?;
    let _lock = acquire_instance_lock(&paths.lock_path)?;

    if paths.socket_path.exists() {
        let _ = std::fs::remove_file(&paths.socket_path);
    }

    let listener = UnixListener::bind(&paths.socket_path)?;
    std::fs::set_permissions(&paths.socket_path, std::fs::Permissions::from_mode(0o600))?;

    let http = crate::http::HttpClient::new();

    let (art_cache, art_handle) = ArtCache::start(
        paths.art_cache_dir.clone(),
        tuning.art_cache_max_bytes,
        tuning.art_fetch_concurrency,
        http.clone(),
    )
    .await?;
    let art_url = art_cache.base_url().to_string();

    let (events_tx, _) = broadcast::channel::<ServerEvent>(256);
    let engine = EngineController::new(paths.clone(), &tuning, http, art_cache, events_tx.clone());
    if let Err(e) = engine.start().await {
        warn!("initial native engine start failed: {e}");
    }
    let watchdog = engine.spawn_watchdog();
    let hypr_watcher = spawn_hypr_reload_watcher(events_tx.clone());

    let shutdown = Arc::new(Notify::new());
    info!(
        "swampbox daemon listening on {} (art cache at {art_url})",
        paths.socket_path.display()
    );

    let sig_fd = create_term_signalfd()?;

    loop {
        let stop = crate::select2(shutdown.notified(), sig_fd.readable());
        match crate::select2(stop, listener.accept()).await {
            crate::Either::Left(crate::Either::Left(())) => {
                info!("bridge.quit requested — shutting down");
                break;
            }
            crate::Either::Left(crate::Either::Right(_)) => {
                info!("received termination signal — shutting down");
                break;
            }
            crate::Either::Right(accept_res) => match accept_res {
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
            },
        }
    }

    watchdog.abort();
    hypr_watcher.abort();
    art_handle.abort();
    let _ = engine.stop().await;
    let _ = std::fs::remove_file(&paths.socket_path);
    Ok(())
}

#[allow(unsafe_code)]
fn create_term_signalfd() -> std::io::Result<tokio::io::unix::AsyncFd<std::os::fd::OwnedFd>> {
    use std::os::fd::FromRawFd;
    unsafe {
        let mut mask: libc::sigset_t = std::mem::zeroed();
        libc::sigemptyset(&raw mut mask);
        libc::sigaddset(&raw mut mask, libc::SIGTERM);
        libc::sigaddset(&raw mut mask, libc::SIGINT);
        if libc::pthread_sigmask(libc::SIG_BLOCK, &raw const mask, std::ptr::null_mut()) != 0 {
            return Err(std::io::Error::last_os_error());
        }
        let fd = libc::signalfd(-1, &raw const mask, libc::SFD_NONBLOCK | libc::SFD_CLOEXEC);
        if fd < 0 {
            return Err(std::io::Error::last_os_error());
        }
        Ok(tokio::io::unix::AsyncFd::register_with_interest(
            std::os::fd::OwnedFd::from_raw_fd(fd),
            tokio::io::Interest::READABLE,
        )?)
    }
}

async fn send_json(tx: &mpsc::Sender<String>, val: &Value) {
    if let Ok(text) = serde_json::to_string(val) {
        let _ = tx.send(text).await;
    }
}

async fn handle_client(
    stream: UnixStream,
    engine: EngineController,
    mut events_rx: broadcast::Receiver<ServerEvent>,
    shutdown: Arc<Notify>,
) -> std::io::Result<()> {
    let (reader, mut writer) = stream.into_split();
    let (out_tx, mut out_rx) = mpsc::channel::<String>(128);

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
                    if let Ok(line) = serde_json::to_string(&msg)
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
        let req = if line.len() > MAX_RPC_LINE_BYTES {
            Err(SwampboxError::bad_args("request exceeds 1 MiB limit"))
        } else {
            let trimmed = line.trim();
            if trimmed.is_empty() {
                continue;
            }
            serde_json::from_str::<RpcRequest>(trimmed)
                .map_err(|e| SwampboxError::bad_args(format!("invalid json: {e}")))
        };
        let req = match req {
            Ok(r) => r,
            Err(err) => {
                send_json(&out_tx, &rpc_err(0, &err)).await;
                continue;
            }
        };

        let eng = engine.clone();
        let tx = out_tx.clone();
        let sd = Arc::clone(&shutdown);
        let viz = Arc::clone(&viz_subscribed);
        tokio::spawn(async move {
            let resp = match dispatch_request(&req, &eng, &sd, &viz).await {
                Ok(data) => rpc_ok(req.id, data),
                Err(err) => rpc_err(req.id, &err),
            };
            send_json(&tx, &resp).await;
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
    let empty = JsonObj::new();
    let obj = as_obj(&req.args, &empty)?;

    match req.op.as_str() {
        "bridge.quit" => {
            shutdown.notify_one();
            Ok(json!({ "quitting": true }))
        }
        "visualizer.subscribe" => {
            let enabled = opt_bool(obj, "enabled")?.unwrap_or(true);
            let prev = viz_subscribed.swap(enabled, Ordering::AcqRel);
            if enabled && !prev {
                engine.add_visualizer_subscriber();
            } else if !enabled && prev {
                engine.remove_visualizer_subscriber();
            }
            Ok(json!({ "subscribed": enabled }))
        }
        op => engine.execute(op, obj).await,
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
    events_tx: broadcast::Sender<ServerEvent>,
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
                            let _ = events_tx.send(ServerEvent::new("hypr.reloaded", json!({})));
                        }
                    }
                }
                Err(e) => debug!("hypr socket2 connect failed: {e}"),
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
