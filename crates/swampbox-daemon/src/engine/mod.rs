#![allow(clippy::cast_possible_wrap)]

mod handlers;
mod persistence;
mod queue;

use std::collections::HashMap;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::Duration;

use log::{info, warn};
use serde::Deserialize;
use serde_json::{Value, json};
use swampbox_core::config::{DaemonTuning, Paths, pick_browser};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::{
    AccountChannel, AccountSnapshot, EngineSnapshot, EngineStatus, EqConfig, QueueAddMode,
    RepeatMode, StartConfig, Track, TrackRef, TransportAction,
};
use swampbox_core::now_ms;
use swampbox_core::protocol::{
    JsonObj, opt_bool, opt_id, opt_str, parse_enum, parse_eq_config, req_bool, req_f64, req_id,
    req_str, req_usize, validate_browse_id, validate_list_id, validate_sink, validate_video_id,
};
use tokio::sync::{Mutex, Notify, RwLock, broadcast, oneshot};
use tokio::task::JoinHandle;

use self::queue::{QueueState, shuffle_slice};
use crate::art::ArtCache;
use crate::audio;
use crate::auth::{self, AuthStore};
use crate::ejs::EjsSolver;
use crate::innertube::InnerTube;
use crate::mpris::{MprisCommand, MprisHandle, MprisState};
use crate::offline::OfflineStore;
use crate::parse;
use crate::player::{AudioPlayer, PlayerCmd, PlayerEvent, VisualizerAnalyzer, VisualizerFrame};
use crate::stream::StreamResolver;

const ENGINE_VERSION: &str = concat!(env!("CARGO_PKG_VERSION"), "-native");
const STATE_SAVE_INTERVAL_MS: u64 = 5_000;
const STREAM_HEAL_COOLDOWN_MS: u64 = 15_000;
const PREFETCH_LEAD_SECS: f64 = 15.0;

#[derive(Debug, Clone)]
pub struct BroadcastMsg {
    pub event: String,
    pub data: Value,
}

#[derive(Debug, Clone)]
struct PlaybackState {
    track_loaded: bool,
    playing: bool,
    buffering: bool,
    ended: bool,
    position: f64,
    duration: f64,
    at_ms: u64,
    volume: u8,
    muted: bool,
    repeat: RepeatMode,
    shuffled: bool,
    audio_itag: String,
    offline_playing: bool,
    like_cache: HashMap<String, String>,
    eq: EqConfig,
    last_saved_ms: u64,
    last_heal_vid: String,
    last_heal_ms: u64,
    prefetched_next: Option<(usize, String)>,
}

impl Default for PlaybackState {
    fn default() -> Self {
        Self {
            track_loaded: false,
            playing: false,
            buffering: false,
            ended: false,
            position: 0.0,
            duration: 0.0,
            at_ms: now_ms(),
            volume: 100,
            muted: false,
            repeat: RepeatMode::None,
            shuffled: false,
            audio_itag: String::new(),
            offline_playing: false,
            like_cache: HashMap::new(),
            eq: EqConfig::default(),
            last_saved_ms: 0,
            last_heal_vid: String::new(),
            last_heal_ms: 0,
            prefetched_next: None,
        }
    }
}

#[derive(Default)]
struct RuntimeHandles {
    player: Option<AudioPlayer>,
    mpris: Option<MprisHandle>,
    tasks: Vec<JoinHandle<()>>,
    signin_cancel: Option<oneshot::Sender<()>>,
}

impl std::fmt::Debug for RuntimeHandles {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("RuntimeHandles")
            .field("player_active", &self.player.is_some())
            .field("mpris_active", &self.mpris.is_some())
            .field("tasks", &self.tasks.len())
            .field("signin_active", &self.signin_cancel.is_some())
            .finish()
    }
}

#[derive(Debug)]
struct EngineState {
    engine: EngineSnapshot,
    account: AccountSnapshot,
    channels: Vec<AccountChannel>,
    start_cfg: StartConfig,
    queue: QueueState,
    pb: PlaybackState,
}

#[derive(Debug, Clone)]
pub struct EngineController {
    paths: Paths,
    tuning: DaemonTuning,
    http: reqwest::Client,
    art: ArtCache,
    events_tx: broadcast::Sender<BroadcastMsg>,
    auth: AuthStore,
    innertube: InnerTube,
    streams: StreamResolver,
    offline: OfflineStore,
    state: Arc<RwLock<EngineState>>,
    runtime: Arc<Mutex<RuntimeHandles>>,
    viz_subscribers: Arc<AtomicUsize>,
    viz_notify: Arc<Notify>,
}

impl EngineController {
    pub fn new(
        paths: Paths,
        tuning: DaemonTuning,
        http: reqwest::Client,
        art: ArtCache,
        events_tx: broadcast::Sender<BroadcastMsg>,
    ) -> Self {
        let auth = AuthStore::load(paths.data_dir.join("session.json"));
        let innertube = InnerTube::new(http.clone(), auth.clone());
        let ejs = EjsSolver::new(&paths.cache_dir);
        let streams = StreamResolver::new(http.clone(), auth.clone(), ejs);
        let offline = OfflineStore::new(
            &paths.offline_cache_dir,
            tuning.offline_cache_max_bytes,
            tuning.offline_download_concurrency,
            http.clone(),
            streams.clone(),
            art.clone(),
            events_tx.clone(),
        );

        let engine_snap = EngineSnapshot {
            status: EngineStatus::Stopped,
            error: String::new(),
            pid: std::process::id(),
            version: ENGINE_VERSION.to_string(),
            art_base_url: art.base_url().to_string(),
        };

        Self {
            paths,
            tuning,
            http,
            art,
            events_tx,
            auth,
            innertube,
            streams,
            offline,
            state: Arc::new(RwLock::new(EngineState {
                engine: engine_snap,
                account: AccountSnapshot::default(),
                channels: Vec::new(),
                start_cfg: StartConfig::default(),
                queue: QueueState::default(),
                pb: PlaybackState::default(),
            })),
            runtime: Arc::new(Mutex::new(RuntimeHandles::default())),
            viz_subscribers: Arc::new(AtomicUsize::new(0)),
            viz_notify: Arc::new(Notify::new()),
        }
    }

    pub fn add_visualizer_subscriber(&self) {
        self.viz_subscribers.fetch_add(1, Ordering::AcqRel);
        self.viz_notify.notify_one();
    }

    pub fn remove_visualizer_subscriber(&self) {
        let _ = self
            .viz_subscribers
            .try_update(Ordering::AcqRel, Ordering::Acquire, |n| {
                Some(n.saturating_sub(1))
            });
        self.viz_notify.notify_one();
    }

    pub fn art_cache(&self) -> &ArtCache {
        &self.art
    }

    pub async fn set_start_config(&self, config: StartConfig) {
        let vol = config.start_volume.as_percent();
        let (norm, xfade, trim, max_mb) = (
            config.normalize_loudness,
            config.crossfade_secs.min(12),
            config.trim_silence,
            config.offline_max_mb,
        );
        {
            let mut st = self.state.write().await;
            if let Some(v) = vol {
                st.pb.volume = v;
            }
            st.start_cfg = config;
        }
        if let Some(v) = vol {
            let _ = self.send_player(PlayerCmd::SetVolume(v)).await;
        }
        let _ = self
            .send_player(PlayerCmd::SetNormalizeLoudness(norm))
            .await;
        let _ = self.send_player(PlayerCmd::SetCrossfade(xfade)).await;
        let _ = self.send_player(PlayerCmd::SetTrimSilence(trim)).await;
        self.offline
            .set_max_bytes(max_mb.saturating_mul(1024 * 1024));
    }

    pub async fn hello_payload(&self) -> Value {
        let (engine, account, channels, player, queue) = {
            let st = self.state.read().await;
            let (player, _) = self.format_player_and_mpris(&st);
            let queue = self.format_queue(&st);
            (
                st.engine.clone(),
                st.account.clone(),
                st.channels.clone(),
                player,
                queue,
            )
        };
        let offline = self.offline.snapshot_json().await;
        json!({
            "artBaseUrl": self.art.base_url(),
            "engine": engine,
            "account": account,
            "channels": channels,
            "player": player,
            "queue": queue,
            "offline": offline,
        })
    }

    /// Background watchdog: periodically rotates Google cookies (every 15 min) and updates
    /// lightweight RSS stats without ever spawning a browser.
    pub fn spawn_watchdog(&self) -> JoinHandle<()> {
        let this = self.clone();
        tokio::spawn(async move {
            let mut interval = tokio::time::interval(Duration::from_mins(15));
            interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);
            interval.tick().await; // skip immediate first tick
            loop {
                interval.tick().await;
                if this.auth.is_signed_in().await
                    && let Err(e) = this.auth.rotate_cookies(&this.http).await
                {
                    warn!("periodic RotateCookies failed: {e}");
                }
            }
        })
    }

    pub async fn start(&self) -> Result<EngineSnapshot> {
        {
            let rt = self.runtime.lock().await;
            if rt.player.is_some() {
                return Ok(self.state.read().await.engine.clone());
            }
        }

        self.set_engine_status(EngineStatus::Starting, "").await;

        let (player, mut player_rx) = AudioPlayer::spawn(self.http.clone())?;
        let (
            initial_vol,
            initial_muted,
            initial_eq,
            initial_normalize,
            initial_crossfade,
            initial_trim,
        ) = {
            let st = self.state.read().await;
            (
                st.pb.volume,
                st.pb.muted,
                st.pb.eq.clone(),
                st.start_cfg.normalize_loudness,
                st.start_cfg.crossfade_secs.min(12),
                st.start_cfg.trim_silence,
            )
        };
        let _ = player.send(PlayerCmd::SetVolume(initial_vol));
        let _ = player.send(PlayerCmd::SetMuted(initial_muted));
        let _ = player.send(PlayerCmd::SetEq(initial_eq));
        let _ = player.send(PlayerCmd::SetNormalizeLoudness(initial_normalize));
        let _ = player.send(PlayerCmd::SetCrossfade(initial_crossfade));
        let _ = player.send(PlayerCmd::SetTrimSilence(initial_trim));

        let mpris_pair = MprisHandle::start();
        let mut tasks = Vec::new();

        // Spawn native audio event handler
        let this_player = self.clone();
        tasks.push(tokio::spawn(async move {
            while let Some(ev) = player_rx.recv().await {
                this_player.handle_player_event(ev).await;
            }
        }));

        // Spawn on-demand 30 Hz audio visualizer emitter (sleeps at 0% CPU when unsubscribed)
        let viz_tap = player.visualizer_tap();
        let viz_subs = Arc::clone(&self.viz_subscribers);
        let viz_notify = Arc::clone(&self.viz_notify);
        let viz_events = self.events_tx.clone();
        let viz_state = Arc::clone(&self.state);
        tasks.push(tokio::spawn(async move {
            let mut analyzer = VisualizerAnalyzer::new();
            let mut interval = tokio::time::interval(Duration::from_millis(33));
            interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
            let mut sent_zero = true;

            loop {
                if viz_subs.load(Ordering::Acquire) == 0 {
                    viz_tap.set_enabled(false);
                    sent_zero = true;
                    viz_notify.notified().await;
                    continue;
                }

                let playing = {
                    let st = viz_state.read().await;
                    st.pb.playing && !st.pb.buffering
                };
                viz_tap.set_enabled(playing);

                interval.tick().await;

                if viz_subs.load(Ordering::Acquire) == 0 {
                    viz_tap.set_enabled(false);
                    continue;
                }

                let frame = analyzer.tick(&viz_tap);
                if frame.is_silent() {
                    if !sent_zero {
                        let _ = viz_events.send(BroadcastMsg {
                            event: "visualizer".to_string(),
                            data: json!(VisualizerFrame::ZERO),
                        });
                        sent_zero = true;
                    }
                } else {
                    sent_zero = false;
                    let _ = viz_events.send(BroadcastMsg {
                        event: "visualizer".to_string(),
                        data: json!(frame),
                    });
                }
            }
        }));

        // Spawn MPRIS command handler if session bus registration succeeded
        let mpris_handle = if let Some((handle, mut mpris_rx)) = mpris_pair {
            let this_mpris = self.clone();
            tasks.push(tokio::spawn(async move {
                while let Some(cmd) = mpris_rx.recv().await {
                    this_mpris.handle_mpris_command(cmd).await;
                }
            }));
            Some(handle)
        } else {
            None
        };

        {
            let mut rt = self.runtime.lock().await;
            rt.player = Some(player);
            rt.mpris = mpris_handle;
            rt.tasks = tasks;
        }

        self.refresh_account_from_store(false).await;
        self.restore_playback_state().await;
        self.set_engine_status(EngineStatus::Ready, "").await;
        self.broadcast_player().await;
        self.broadcast_queue().await;

        info!("native Swampbox engine ready (pure-Rust audio + PipeWire + MPRIS2)");
        Ok(self.state.read().await.engine.clone())
    }

    pub async fn stop(&self) -> Result<()> {
        let was_running = self.runtime.lock().await.player.is_some();
        if was_running {
            self.save_playback_state().await;
        }
        let (player, tasks, cancel) = {
            let mut rt = self.runtime.lock().await;
            (
                rt.player.take(),
                std::mem::take(&mut rt.tasks),
                rt.signin_cancel.take(),
            )
        };
        if let Some(tx) = cancel {
            let _ = tx.send(());
        }
        if let Some(player) = player {
            let _ = player.send(PlayerCmd::Shutdown);
        }
        for t in tasks {
            t.abort();
        }
        {
            let mut st = self.state.write().await;
            st.pb.playing = false;
            st.pb.buffering = false;
        }
        self.set_engine_status(EngineStatus::Stopped, "").await;
        Ok(())
    }

    pub async fn restart(&self) -> Result<EngineSnapshot> {
        self.stop().await?;
        self.start().await
    }

    /// Launch OAuth-like auto-closing login popup, capture isolated cookies, and refresh channels.
    pub async fn begin_signin(&self) -> Result<()> {
        let configured = self.state.read().await.start_cfg.browser.clone();
        let browser = pick_browser(if configured.is_empty() {
            None
        } else {
            Some(configured.as_str())
        })
        .ok_or_else(|| {
            SwampboxError::new(
                ErrorCode::BrowserMissing,
                "no Chromium-family browser found for one-shot login popup",
            )
        })?;

        let (cancel_tx, cancel_rx) = oneshot::channel();
        {
            let mut rt = self.runtime.lock().await;
            if let Some(prev) = rt.signin_cancel.take() {
                let _ = prev.send(());
            }
            rt.signin_cancel = Some(cancel_tx);
        }

        self.set_engine_status(EngineStatus::Signin, "").await;

        let this = self.clone();
        let temp_dir = self.paths.runtime_dir.join("login-tmp");
        let max_wait = Duration::from_secs(self.tuning.signin_max_seconds);

        tokio::spawn(async move {
            let res = auth::run_oauth_like_login(&browser, &temp_dir, cancel_rx, max_wait).await;
            {
                let mut rt = this.runtime.lock().await;
                rt.signin_cancel = None;
            }
            match res {
                Ok(session) => {
                    if let Err(e) = this.auth.replace_session(session).await {
                        warn!("failed to save login session: {e}");
                    } else {
                        let _ = this.auth.rotate_cookies(&this.http).await;
                        this.refresh_account_from_store(true).await;
                    }
                }
                Err(e) => {
                    warn!("sign-in did not complete: {e}");
                }
            }
            let next_status = if this.runtime.lock().await.player.is_some() {
                EngineStatus::Ready
            } else {
                EngineStatus::Stopped
            };
            this.set_engine_status(next_status, "").await;
        });

        Ok(())
    }

    pub async fn cancel_signin(&self) -> Result<()> {
        let tx = self.runtime.lock().await.signin_cancel.take();
        if let Some(cancel) = tx {
            let _ = cancel.send(());
        }
        Ok(())
    }

    async fn store_and_emit_channels(
        &self,
        mut list: Vec<AccountChannel>,
        active_page: &str,
    ) -> Vec<AccountChannel> {
        for ch in &mut list {
            ch.selected = ch.page_id == active_page;
            if !ch.avatar.is_empty()
                && let Some(proxied) = self.art.proxy_url(&ch.avatar)
            {
                ch.avatar = proxied;
            }
        }
        self.state.write().await.channels = list.clone();
        self.emit("channels", serde_json::to_value(&list).unwrap_or(json!([])));
        list
    }

    async fn reset_session_playback(&self) {
        self.streams.clear_cache().await;
        self.clear_playback_state();
        let _ = self.send_player(PlayerCmd::Stop).await;
        let mut st = self.state.write().await;
        st.pb.track_loaded = false;
        st.pb.playing = false;
        st.pb.buffering = false;
        st.pb.position = 0.0;
        st.pb.duration = 0.0;
        st.pb.like_cache.clear();
        st.queue.clear();
    }

    pub async fn list_accounts(&self) -> Result<Vec<AccountChannel>> {
        if !self.auth.is_signed_in().await {
            return Ok(Vec::new());
        }
        let data = self.innertube.get_account_switcher(10).await?;
        let list = parse::parse_account_channels(&data);
        let active_page = self.auth.page_id().await.unwrap_or_default();
        Ok(self.store_and_emit_channels(list, &active_page).await)
    }

    pub async fn select_account(&self, page_id: Option<String>) -> Result<AccountSnapshot> {
        self.auth.set_page_id(page_id).await?;
        self.reset_session_playback().await;
        self.refresh_account_from_store(false).await;
        self.broadcast_queue().await;
        self.broadcast_player().await;
        Ok(self.state.read().await.account.clone())
    }

    pub async fn signout(&self) -> Result<()> {
        self.auth.clear().await?;
        self.reset_session_playback().await;
        {
            let mut st = self.state.write().await;
            st.account = AccountSnapshot::default();
            st.channels.clear();
        }
        self.emit(
            "account",
            serde_json::to_value(AccountSnapshot::default()).unwrap_or(json!({})),
        );
        self.emit("channels", json!([]));
        self.broadcast_queue().await;
        self.broadcast_player().await;
        Ok(())
    }

    pub async fn erase_profile(&self) -> Result<()> {
        self.signout().await
    }

    async fn refresh_account_from_store(&self, adopt_default: bool) {
        if !self.auth.is_signed_in().await {
            let empty = AccountSnapshot::default();
            {
                let mut st = self.state.write().await;
                st.account = empty.clone();
                st.channels.clear();
            }
            self.emit("account", serde_json::to_value(&empty).unwrap_or(json!({})));
            self.emit("channels", json!([]));
            return;
        }

        // Discover all channels; only auto-adopt Google's `isSelected` channel on fresh login,
        // never when the user explicitly selected their primary account (`page_id = ""`).
        let mut page_id = self.auth.page_id().await.unwrap_or_default();
        if let Ok(switcher) = self.innertube.get_account_switcher(10).await {
            let list = parse::parse_account_channels(&switcher);
            if adopt_default
                && page_id.is_empty()
                && let Some(sel) = list.iter().find(|c| c.selected && !c.page_id.is_empty())
            {
                page_id = sel.page_id.clone();
                let _ = self.auth.set_page_id(Some(page_id.clone())).await;
            }
            self.store_and_emit_channels(list, &page_id).await;
        }

        let mut snap = AccountSnapshot {
            signed_in: true,
            premium: false,
            name: String::new(),
            email: String::new(),
            avatar: String::new(),
            delegated_session_id: page_id.clone(),
        };

        if let Ok(menu) = self
            .innertube
            .call("account/account_menu", json!({}), 10)
            .await
        {
            let info = parse::parse_account_info(&menu);
            snap.name = info
                .get("name")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            snap.email = info
                .get("email")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
            let raw_avatar = info.get("avatar").and_then(Value::as_str).unwrap_or("");
            snap.avatar = if raw_avatar.is_empty() {
                String::new()
            } else {
                self.art
                    .proxy_url(raw_avatar)
                    .unwrap_or_else(|| raw_avatar.to_string())
            };
        }

        self.state.write().await.account = snap.clone();
        self.emit("account", serde_json::to_value(&snap).unwrap_or(json!({})));
    }

    /// Dispatch engine, account, playback, and InnerTube operations natively in pure Rust.
    pub async fn execute(&self, op: &str, obj: &JsonObj) -> Result<Value> {
        let mut out = match op {
            "hello" => return Ok(self.hello_payload().await),
            "engine.start" => return Ok(serde_json::to_value(self.start().await?)?),
            "engine.stop" => {
                self.stop().await?;
                return Ok(json!({ "stopped": true }));
            }
            "engine.restart" => return Ok(serde_json::to_value(self.restart().await?)?),
            "signin.begin" => {
                self.begin_signin().await?;
                return Ok(json!({ "started": true }));
            }
            "signin.cancel" => {
                self.cancel_signin().await?;
                return Ok(json!({ "cancelled": true }));
            }
            "account.list" => return Ok(json!({ "accounts": self.list_accounts().await? })),
            "account.select" => {
                let page_id = opt_str(obj, "pageId", 128)?;
                return Ok(serde_json::to_value(self.select_account(page_id).await?)?);
            }
            "signout" => {
                self.signout().await?;
                return Ok(json!({ "signedOut": true }));
            }
            "profile.erase" => {
                self.erase_profile().await?;
                return Ok(json!({ "erased": true }));
            }
            "art" => {
                let url = req_str(obj, "url", 2048)?;
                let path = self.art.fetch_to_disk(&url).await?;
                return Ok(json!({
                    "path": path.display().to_string(),
                    "url": format!("file://{}", path.display()),
                }));
            }
            "cache.clear" => return Ok(json!({ "removed": self.art.clear().await? })),
            "start.set" => {
                let config = StartConfig::deserialize(Value::Object(obj.clone()))
                    .map_err(|e| SwampboxError::bad_args(format!("start.set: {e}")))?;
                self.set_start_config(config).await;
                return Ok(json!({ "saved": true }));
            }
            "audio.move" => {
                let sink = validate_sink(obj)?;
                let moved = audio::move_engine_streams(std::process::id(), &sink).await?;
                return Ok(json!({ "moved": moved, "sink": sink }));
            }
            "eq.set" => {
                let eq = parse_eq_config(obj)?;
                self.state.write().await.pb.eq = eq.clone();
                let _ = self.send_player(PlayerCmd::SetEq(eq)).await;
                self.save_playback_state().await;
                return Ok(json!({ "applied": true, "built": true }));
            }
            "state" => self.build_player_json().await,
            "transport" => {
                self.handle_transport(parse_enum(obj, "action")?).await?;
                json!({ "ok": true })
            }
            "seek" => {
                let seconds = req_f64(obj, "seconds", 0.0, 86_400.0)?;
                {
                    let mut st = self.state.write().await;
                    st.pb.position = if st.pb.duration > 0.0 {
                        seconds.clamp(0.0, st.pb.duration)
                    } else {
                        seconds.max(0.0)
                    };
                    st.pb.at_ms = now_ms();
                }
                self.send_player(PlayerCmd::Seek(seconds)).await?;
                self.broadcast_player().await;
                self.save_playback_state().await;
                json!({ "seconds": seconds })
            }
            "volume" => {
                let level = req_usize(obj, "level", 100)? as u8;
                self.state.write().await.pb.volume = level;
                self.send_player(PlayerCmd::SetVolume(level)).await?;
                self.broadcast_player().await;
                self.save_playback_state().await;
                json!({ "volume": level })
            }
            "mute" => {
                let muted = req_bool(obj, "muted")?;
                self.state.write().await.pb.muted = muted;
                self.send_player(PlayerCmd::SetMuted(muted)).await?;
                self.broadcast_player().await;
                self.save_playback_state().await;
                json!({ "muted": muted })
            }
            "repeat" => {
                let mode = parse_enum(obj, "mode")?;
                self.state.write().await.pb.repeat = mode;
                self.invalidate_prefetch().await;
                self.broadcast_player().await;
                json!({ "repeat": mode })
            }
            "shuffle" => {
                self.handle_shuffle().await?;
                json!({ "shuffled": true })
            }
            "play" | "radio" => self.handle_play(obj, op == "radio").await?,
            "search" => {
                let continuation = opt_str(obj, "continuation", 1024)?;
                let q = if continuation.is_some() {
                    opt_str(obj, "q", 200)?.unwrap_or_default()
                } else {
                    req_str(obj, "q", 200)?
                };
                let filter = match obj.get("filter") {
                    Some(v) if !v.is_null() && v != "" => Some(parse_enum(obj, "filter")?),
                    _ => None,
                };
                self.handle_search(&q, filter, continuation.as_deref())
                    .await?
            }
            "suggest" => self.handle_suggest(&req_str(obj, "q", 200)?).await?,
            "browse" => {
                let id = req_id(obj, "id", validate_browse_id)?;
                let continuation = opt_str(obj, "continuation", 1024)?;
                self.handle_browse(&id, continuation.as_deref()).await?
            }
            "home" => self.handle_home().await?,
            "library" => self.handle_library(parse_enum(obj, "section")?).await?,
            "queue" => self.build_queue_json().await,
            "queue.add" => self.handle_queue_add(obj).await?,
            "queue.move" => {
                self.handle_queue_move(
                    req_usize(obj, "from", 10_000)?,
                    req_usize(obj, "to", 10_000)?,
                )
                .await?
            }
            "queue.remove" => {
                self.handle_queue_remove(req_usize(obj, "index", 10_000)?)
                    .await?
            }
            "queue.jump" => {
                self.play_index(req_usize(obj, "index", 10_000)?).await?;
                json!({ "jumped": true })
            }
            "queue.more" => self.handle_queue_more().await?,
            "like" => {
                self.handle_like(
                    &req_id(obj, "videoId", validate_video_id)?,
                    parse_enum(obj, "status")?,
                )
                .await?
            }
            "lyrics" => {
                self.handle_lyrics(&req_id(obj, "videoId", validate_video_id)?)
                    .await?
            }
            "playlist.create" => {
                let title = req_str(obj, "title", 150)?;
                let mut video_ids = Vec::new();
                if let Some(arr) = obj.get("videoIds").and_then(Value::as_array) {
                    if arr.len() > 50 {
                        return Err(SwampboxError::bad_args("too many videoIds"));
                    }
                    for item in arr {
                        let s = item
                            .as_str()
                            .ok_or_else(|| SwampboxError::bad_args("videoIds must be strings"))?;
                        validate_video_id(s)?;
                        video_ids.push(s.to_string());
                    }
                }
                self.handle_playlist_create(&title, &video_ids).await?
            }
            "playlist.options" => {
                self.handle_playlist_options(&req_id(obj, "videoId", validate_video_id)?)
                    .await?
            }
            "playlist.add" => {
                self.handle_playlist_add(
                    &req_id(obj, "playlistId", validate_list_id)?,
                    &req_id(obj, "videoId", validate_video_id)?,
                    opt_bool(obj, "force")?.unwrap_or(false),
                )
                .await?
            }
            "account.info" => self.handle_account_info().await?,
            "offline.status" => self.offline.snapshot_json().await,
            "offline.pin" => self.handle_offline_pin(obj).await?,
            "offline.unpin" => self.handle_offline_unpin(obj).await?,
            "offline.play" => self.handle_offline_play(obj).await?,
            "offline.clear" => self.offline.clear_all().await?,
            _ => {
                return Err(SwampboxError::new(
                    ErrorCode::UnknownOp,
                    format!("unknown op: {op}"),
                ));
            }
        };

        self.art.rewrite_json(&mut out);
        Ok(out)
    }

    async fn resume_or_unpause(&self) -> Result<()> {
        let resume = {
            let st = self.state.read().await;
            if (!st.pb.track_loaded || st.pb.ended) && st.queue.index >= 0 {
                let start_at = if st.pb.ended { 0.0 } else { st.pb.position };
                Some((st.queue.index as usize, start_at))
            } else {
                None
            }
        };
        if let Some((idx, start_at)) = resume {
            return self.play_index_at(idx, start_at).await;
        }
        self.send_player(PlayerCmd::SetPaused(false)).await
    }

    async fn handle_transport(&self, action: TransportAction) -> Result<()> {
        match action {
            TransportAction::Play => self.resume_or_unpause().await?,
            TransportAction::Pause => {
                self.send_player(PlayerCmd::SetPaused(true)).await?;
                self.save_playback_state().await;
            }
            TransportAction::Toggle => {
                if self.state.read().await.pb.playing {
                    self.send_player(PlayerCmd::SetPaused(true)).await?;
                    self.save_playback_state().await;
                } else {
                    self.resume_or_unpause().await?;
                }
            }
            TransportAction::Next => {
                self.advance_queue(1).await?;
            }
            TransportAction::Previous => {
                let pos = self.state.read().await.pb.position;
                if pos > 3.0 {
                    self.send_player(PlayerCmd::Seek(0.0)).await?;
                } else {
                    self.advance_queue(-1).await?;
                }
            }
        }
        Ok(())
    }

    async fn handle_shuffle(&self) -> Result<()> {
        {
            let mut st = self.state.write().await;
            if st.queue.items.len() <= 2 {
                return Ok(());
            }
            st.queue.shuffle_tail(now_ms());
            st.pb.shuffled = true;
        }
        self.broadcast_queue_changed().await;
        Ok(())
    }

    async fn handle_play(&self, obj: &JsonObj, is_radio: bool) -> Result<Value> {
        let video_id_opt = opt_id(obj, "videoId", validate_video_id)?;
        let playlist_id_opt = opt_id(obj, "playlistId", validate_list_id)?;
        if video_id_opt.is_none() && playlist_id_opt.is_none() {
            return Err(SwampboxError::bad_args(
                "play requires videoId or playlistId",
            ));
        }
        let video_id = video_id_opt.as_deref().unwrap_or("");
        let mut playlist_id = playlist_id_opt.unwrap_or_default();
        let params_opt = opt_str(obj, "params", 200)?;
        let params = params_opt.as_deref().unwrap_or("");
        let shuffle = opt_bool(obj, "shuffle")?.unwrap_or(false);

        if is_radio && playlist_id.is_empty() && !video_id.is_empty() {
            playlist_id = format!("RDAMVM{video_id}");
        }

        let mut next_body = serde_json::Map::new();
        next_body.insert("isAudioOnly".to_string(), Value::Bool(true));
        if !video_id.is_empty() {
            next_body.insert("videoId".to_string(), Value::String(video_id.to_string()));
        }
        if !playlist_id.is_empty() {
            next_body.insert("playlistId".to_string(), Value::String(playlist_id.clone()));
        }
        if !params.is_empty() {
            next_body.insert("params".to_string(), Value::String(params.to_string()));
        }

        let mut watch = match self
            .innertube
            .call("next", Value::Object(next_body), 12)
            .await
        {
            Ok(data) => parse::parse_watch_info(&data),
            Err(e) => {
                warn!("InnerTube next failed ({e}); falling back to direct single-track play");
                parse::WatchInfo::default()
            }
        };

        if watch.queue.is_empty() && !video_id.is_empty() {
            let fallback_track = self
                .offline
                .cached_track(video_id)
                .await
                .unwrap_or_else(|| Track::minimal(video_id, playlist_id.clone(), params));
            watch.queue.push(fallback_track);
        }

        if watch.queue.is_empty() {
            return Err(SwampboxError::new(
                ErrorCode::PageError,
                "no playable tracks returned for request",
            ));
        }

        if shuffle && watch.queue.len() > 1 {
            let start = usize::from(!video_id.is_empty());
            shuffle_slice(&mut watch.queue[start..], now_ms());
        }

        let start_idx = if video_id.is_empty() {
            0
        } else {
            watch
                .queue
                .iter()
                .position(|t| t.video_id == video_id)
                .unwrap_or(0)
        };

        {
            let mut st = self.state.write().await;
            cache_track_likes_in(&mut st.pb.like_cache, &watch.queue);
            if !watch.like_status.is_empty() && !watch.queue[start_idx].video_id.is_empty() {
                st.pb.like_cache.insert(
                    watch.queue[start_idx].video_id.clone(),
                    watch.like_status.clone(),
                );
            }
            st.queue.items = watch.queue;
            st.queue.index = start_idx as i64;
            st.queue.continuation = watch.continuation;
            st.queue.playlist_id = playlist_id;
            st.queue.version += 1;
            st.pb.shuffled = shuffle;
        }

        self.play_index(start_idx).await?;
        Ok(self.build_player_json().await)
    }

    async fn play_index(&self, index: usize) -> Result<()> {
        self.play_index_at(index, 0.0).await
    }

    async fn play_index_at(&self, index: usize, seek_secs: f64) -> Result<()> {
        let (video_id, next_vid) = {
            let mut st = self.state.write().await;
            if index >= st.queue.items.len() {
                return Err(SwampboxError::bad_args("queue index out of range"));
            }
            let video_id = st.queue.items[index].video_id.clone();
            if video_id.is_empty() {
                return Err(SwampboxError::bad_args("track missing videoId"));
            }
            st.queue.index = index as i64;
            let next_vid = st
                .queue
                .items
                .get(index + 1)
                .map(|t| t.video_id.clone())
                .filter(|v| !v.is_empty());
            st.pb.buffering = true;
            st.pb.ended = false;
            st.pb.position = seek_secs.max(0.0);
            st.pb.at_ms = now_ms();
            st.pb.prefetched_next = None;
            (video_id, next_vid)
        };
        self.broadcast_queue().await;
        self.broadcast_player().await;

        let (resolved, is_offline) = match self.offline.get_playable(&video_id).await {
            Some(local) => (local, true),
            None => (self.streams.resolve(&video_id).await?, false),
        };

        // Fill in missing metadata from `/player` if track was played by raw videoId.
        {
            let mut st = self.state.write().await;
            if let Some(slot) = st.queue.items.get_mut(index) {
                if slot.title.is_empty() && !resolved.title.is_empty() {
                    slot.title.clone_from(&resolved.title);
                }
                if slot.artists.is_empty() && !resolved.author.is_empty() {
                    slot.artists.push(TrackRef {
                        name: resolved.author.clone(),
                        id: String::new(),
                    });
                }
                if slot.duration <= 0.0 && resolved.duration_secs > 0.0 {
                    slot.duration = resolved.duration_secs;
                }
            }
            st.pb.audio_itag = resolved.itag.to_string();
            st.pb.offline_playing = is_offline;
            if resolved.duration_secs > 0.0 {
                st.pb.duration = resolved.duration_secs;
            }
        }

        self.send_player(PlayerCmd::LoadUrl {
            video_id: video_id.clone(),
            url: resolved.url,
            user_agent: resolved.user_agent,
            start_paused: false,
            seek_secs: seek_secs.max(0.0),
            loudness_db: resolved.loudness_db,
        })
        .await?;
        self.state.write().await.pb.track_loaded = true;
        self.save_playback_state().await;
        if !is_offline {
            self.spawn_like_status_refresh(video_id);
        }

        // Pre-warm next track's stream URL in background for instant track transitions.
        if let Some(nvid) = next_vid {
            let streams = self.streams.clone();
            let offline = self.offline.clone();
            tokio::spawn(async move {
                if !offline.is_cached(&nvid).await {
                    let _ = streams.resolve(&nvid).await;
                }
            });
        }

        self.broadcast_player().await;
        Ok(())
    }

    async fn advance_queue(&self, delta: i64) -> Result<()> {
        let (target_idx, need_more) = {
            let st = self.state.read().await;
            let len = st.queue.items.len() as i64;
            if len == 0 {
                return Ok(());
            }
            let next = st.queue.index + delta;
            let resolved = if next >= 0 && next < len {
                Some(next as usize)
            } else if st.pb.repeat == RepeatMode::All {
                Some(((next % len) + len) as usize % (len as usize))
            } else {
                None
            };
            let near_end = next >= len - 2 && !st.queue.continuation.is_empty();
            (resolved, near_end)
        };

        if let Some(idx) = target_idx {
            self.play_index(idx).await?;
            if need_more {
                let this = self.clone();
                tokio::spawn(async move {
                    let _ = this.handle_queue_more().await;
                });
            }
        } else if delta > 0 {
            {
                let mut st = self.state.write().await;
                st.pb.ended = true;
                st.pb.playing = false;
            }
            self.broadcast_player().await;
        }
        Ok(())
    }

    async fn invalidate_prefetch(&self) {
        self.state.write().await.pb.prefetched_next = None;
        let _ = self.send_player(PlayerCmd::ClearPrefetch).await;
    }

    async fn broadcast_queue_changed(&self) {
        self.invalidate_prefetch().await;
        self.broadcast_queue().await;
        self.broadcast_player().await;
    }

    async fn mark_playback_stopped(&self) {
        {
            let mut st = self.state.write().await;
            st.pb.track_loaded = false;
            st.pb.playing = false;
            st.pb.buffering = false;
        }
        self.broadcast_player().await;
    }

    async fn maybe_prefetch_next(&self, position: f64, duration: f64) {
        if duration <= 0.0 {
            return;
        }
        let Some((next_idx, next_vid)) = ({
            let mut st = self.state.write().await;
            let xfade = st.start_cfg.crossfade_secs.min(12);
            let lead_secs = PREFETCH_LEAD_SECS.max(f64::from(xfade) + 8.0);
            if (duration - position) > lead_secs {
                None
            } else if let Some((idx, vid)) = st.queue.next_track_target(st.pb.repeat)
                && st.pb.prefetched_next.as_ref() != Some(&(idx, vid.clone()))
            {
                st.pb.prefetched_next = Some((idx, vid.clone()));
                Some((idx, vid))
            } else {
                None
            }
        }) else {
            return;
        };

        let this = self.clone();
        tokio::spawn(async move {
            let resolved_res = match this.offline.get_playable(&next_vid).await {
                Some(local) => Ok(local),
                None => this.streams.resolve(&next_vid).await,
            };
            match resolved_res {
                Ok(resolved) => {
                    let still_target = this.state.read().await.pb.prefetched_next.as_ref()
                        == Some(&(next_idx, next_vid.clone()));
                    if still_target {
                        let _ = this
                            .send_player(PlayerCmd::PrefetchNext {
                                video_id: next_vid,
                                url: resolved.url,
                                user_agent: resolved.user_agent,
                                loudness_db: resolved.loudness_db,
                            })
                            .await;
                    }
                }
                Err(e) => {
                    warn!("stream prefetch resolve failed for {next_vid}: {e}");
                    let mut st = this.state.write().await;
                    if st.pb.prefetched_next.as_ref() == Some(&(next_idx, next_vid)) {
                        st.pb.prefetched_next = None;
                    }
                }
            }
        });
    }

    async fn handle_player_event(&self, ev: PlayerEvent) {
        match ev {
            PlayerEvent::State {
                playing,
                buffering,
                position,
                duration,
            } => {
                let (should_save, effective_dur) = {
                    let mut st = self.state.write().await;
                    let now = now_ms();
                    st.pb.playing = playing;
                    st.pb.buffering = buffering;
                    st.pb.position = position;
                    if duration > 0.0 {
                        st.pb.duration = duration;
                    }
                    st.pb.at_ms = now;
                    let save = if playing
                        && now.saturating_sub(st.pb.last_saved_ms) >= STATE_SAVE_INTERVAL_MS
                    {
                        st.pb.last_saved_ms = now;
                        true
                    } else {
                        false
                    };
                    (save, st.pb.duration)
                };
                if playing && !buffering {
                    self.maybe_prefetch_next(position, effective_dur).await;
                }
                self.broadcast_player().await;
                if should_save {
                    self.save_playback_state().await;
                }
            }
            PlayerEvent::GaplessTransition { video_id, duration } => {
                let is_offline = self.offline.is_cached(&video_id).await;
                let (next_idx, need_more, following_vid) = {
                    let mut st = self.state.write().await;
                    let repeat = st.pb.repeat;
                    let expected = st.queue.next_track_target(repeat);
                    let target_idx = match expected {
                        Some((idx, vid)) if vid == video_id => Some(idx),
                        _ => st.queue.items.iter().position(|t| t.video_id == video_id),
                    };
                    st.pb.position = 0.0;
                    if duration > 0.0 {
                        st.pb.duration = duration;
                    }
                    st.pb.playing = true;
                    st.pb.buffering = false;
                    st.pb.ended = false;
                    st.pb.track_loaded = true;
                    st.pb.offline_playing = is_offline;
                    st.pb.at_ms = now_ms();
                    st.pb.prefetched_next = None;
                    if let Some(idx) = target_idx {
                        st.queue.index = idx as i64;
                        if let Some(slot) = st.queue.items.get_mut(idx)
                            && slot.duration <= 0.0
                            && duration > 0.0
                        {
                            slot.duration = duration;
                        }
                        let len = st.queue.items.len() as i64;
                        let near_end =
                            (idx as i64 + 1) >= len - 2 && !st.queue.continuation.is_empty();
                        let next_after = st.queue.next_track_target(repeat).map(|(_, v)| v);
                        (Some(idx), near_end, next_after)
                    } else {
                        (None, false, None)
                    }
                };

                if next_idx.is_some() {
                    self.save_playback_state().await;
                    self.broadcast_queue().await;
                    self.broadcast_player().await;
                    if !is_offline {
                        self.spawn_like_status_refresh(video_id);
                    }
                }

                if need_more {
                    let this = self.clone();
                    tokio::spawn(async move {
                        let _ = this.handle_queue_more().await;
                    });
                }
                if let Some(fvid) = following_vid {
                    let streams = self.streams.clone();
                    tokio::spawn(async move {
                        let _ = streams.resolve(&fvid).await;
                    });
                }
            }
            PlayerEvent::Ended => {
                let repeat_one_idx = {
                    let st = self.state.read().await;
                    if st.pb.repeat == RepeatMode::One && st.queue.index >= 0 {
                        Some(st.queue.index as usize)
                    } else {
                        None
                    }
                };
                if let Some(idx) = repeat_one_idx {
                    let _ = self.play_index(idx).await;
                } else {
                    let _ = self.advance_queue(1).await;
                }
            }
            PlayerEvent::StreamExpired { position, reason } => {
                warn!("stream URL expired at {position:.1}s ({reason}); attempting auto-heal");
                let heal = {
                    let mut st = self.state.write().await;
                    let idx = usize::try_from(st.queue.index).ok();
                    let vid = st.queue.current_video_id();
                    if let (Some(idx), Some(vid)) = (idx, vid) {
                        let now = now_ms();
                        let allowed = st.pb.last_heal_vid != vid
                            || now.saturating_sub(st.pb.last_heal_ms) >= STREAM_HEAL_COOLDOWN_MS;
                        if allowed {
                            st.pb.last_heal_vid.clone_from(&vid);
                            st.pb.last_heal_ms = now;
                        }
                        Some((idx, vid, allowed))
                    } else {
                        None
                    }
                };

                if let Some((idx, vid, can_heal)) = heal {
                    self.streams.invalidate(&vid).await;
                    if can_heal {
                        info!(
                            "re-resolving expired stream for {vid} and resuming at {position:.1}s"
                        );
                        if let Err(e) = self.play_index_at(idx, position).await {
                            warn!("stream auto-heal failed for {vid}: {e}");
                            self.mark_playback_stopped().await;
                        }
                        return;
                    }
                    warn!("skipping stream auto-heal for {vid} (cooldown active)");
                }

                self.mark_playback_stopped().await;
            }
            PlayerEvent::Error(msg) => {
                warn!("audio playback error: {msg}");
                if let Some(vid) = self.current_video_id().await {
                    self.streams.invalidate(&vid).await;
                }
                self.mark_playback_stopped().await;
            }
        }
    }

    async fn handle_mpris_command(&self, cmd: MprisCommand) {
        match cmd {
            MprisCommand::Play => {
                let _ = self.handle_transport(TransportAction::Play).await;
            }
            MprisCommand::Pause => {
                let _ = self.handle_transport(TransportAction::Pause).await;
            }
            MprisCommand::PlayPause => {
                let _ = self.handle_transport(TransportAction::Toggle).await;
            }
            MprisCommand::Stop => {
                let _ = self.send_player(PlayerCmd::Stop).await;
            }
            MprisCommand::Next => {
                let _ = self.handle_transport(TransportAction::Next).await;
            }
            MprisCommand::Previous => {
                let _ = self.handle_transport(TransportAction::Previous).await;
            }
            MprisCommand::SeekRelativeSecs(delta) => {
                let cur = self.state.read().await.pb.position;
                let _ = self
                    .send_player(PlayerCmd::Seek((cur + delta).max(0.0)))
                    .await;
            }
            MprisCommand::SetPositionSecs(secs) => {
                let _ = self.send_player(PlayerCmd::Seek(secs.max(0.0))).await;
            }
            MprisCommand::SetVolume(vol) => {
                self.state.write().await.pb.volume = vol;
                let _ = self.send_player(PlayerCmd::SetVolume(vol)).await;
                self.broadcast_player().await;
            }
        }
    }

    async fn handle_queue_add(&self, obj: &JsonObj) -> Result<Value> {
        let video_id = opt_id(obj, "videoId", validate_video_id)?;
        let playlist_id = opt_id(obj, "playlistId", validate_list_id)?;
        if video_id.is_none() && playlist_id.is_none() {
            return Err(SwampboxError::bad_args(
                "queue.add requires videoId or playlistId",
            ));
        }
        let mode = if obj.contains_key("mode") {
            parse_enum(obj, "mode")?
        } else {
            QueueAddMode::End
        };
        let mut body = serde_json::Map::new();
        if let Some(vid) = video_id {
            body.insert("videoIds".into(), json!([vid]));
        }
        if let Some(pid) = playlist_id {
            body.insert("playlistId".into(), Value::String(pid));
        }

        let res = self
            .innertube
            .call("music/get_queue", Value::Object(body), 15)
            .await?;
        let entries = parse::parse_queue_entries(&res);
        let added = {
            let mut st = self.state.write().await;
            cache_track_likes_in(&mut st.pb.like_cache, &entries);
            st.queue.add(entries, mode)
        };
        if added > 0 {
            self.broadcast_queue_changed().await;
        }
        Ok(json!({ "added": added }))
    }

    async fn handle_queue_move(&self, from: usize, to: usize) -> Result<Value> {
        let moved = self.state.write().await.queue.move_item(from, to)?;
        if moved {
            self.broadcast_queue_changed().await;
        }
        Ok(json!({ "moved": moved }))
    }

    async fn handle_queue_remove(&self, index: usize) -> Result<Value> {
        self.state.write().await.queue.remove(index)?;
        self.broadcast_queue_changed().await;
        Ok(json!({ "removed": true }))
    }

    async fn handle_queue_more(&self) -> Result<Value> {
        let cont = self.state.read().await.queue.continuation.clone();
        if cont.is_empty() {
            return Ok(json!({ "added": 0 }));
        }
        let data = self
            .innertube
            .call(
                "next",
                json!({ "continuation": cont, "isAudioOnly": true }),
                15,
            )
            .await?;
        let (entries, next_cont) = parse::parse_queue_page(&data);
        let added = entries.len();
        {
            let mut st = self.state.write().await;
            cache_track_likes_in(&mut st.pb.like_cache, &entries);
            st.queue.items.extend(entries);
            st.queue.continuation = next_cont;
            st.queue.version += 1;
        }
        self.broadcast_queue().await;
        self.broadcast_player().await;
        Ok(json!({ "added": added }))
    }

    async fn send_player(&self, cmd: PlayerCmd) -> Result<()> {
        let player = self.runtime.lock().await.player.clone();
        match player {
            Some(player) => player.send(cmd),
            None => Err(SwampboxError::new(
                ErrorCode::EngineStopped,
                "native audio engine is stopped",
            )),
        }
    }

    async fn current_video_id(&self) -> Option<String> {
        self.state.read().await.queue.current_video_id()
    }

    async fn build_player_json(&self) -> Value {
        let st = self.state.read().await;
        self.format_player_and_mpris(&st).0
    }

    fn format_player_and_mpris(&self, st: &EngineState) -> (Value, MprisState) {
        let (q, pb) = (&st.queue, &st.pb);
        let cur = q.current_track();
        let video_id = cur.map_or("", |t| t.video_id.as_str());
        let title = cur.map_or("", |t| t.title.as_str());
        let artists = cur.map_or(&[][..], |t| t.artists.as_slice());
        let artist_names = cur.map_or_else(Vec::new, Track::artist_names);
        let artist = artist_names.join(", ");
        let album = cur.and_then(|t| t.album.as_ref());
        let raw_thumb = cur.map_or("", |t| t.thumb.as_str());
        let thumb = if raw_thumb.is_empty() {
            String::new()
        } else {
            let sized = parse::sized_image(raw_thumb, 544);
            self.art.proxy_url(&sized).unwrap_or(sized)
        };
        let track_dur = cur.map_or(0.0, |t| t.duration);
        let duration = if pb.duration > 0.0 {
            pb.duration
        } else {
            track_dur
        };
        let like = pb
            .like_cache
            .get(video_id)
            .map_or("INDIFFERENT", String::as_str);
        let state = if video_id.is_empty() {
            "idle"
        } else if pb.buffering {
            "buffering"
        } else if pb.playing {
            "playing"
        } else if pb.ended {
            "ended"
        } else {
            "paused"
        };
        let can_next = !q.items.is_empty()
            && (q.index + 1 < q.items.len() as i64 || pb.repeat == RepeatMode::All);
        let can_prev = !q.items.is_empty() && (q.index > 0 || pb.position > 3.0);

        let mpris = MprisState {
            playing: pb.playing,
            has_track: !video_id.is_empty(),
            video_id: video_id.to_string(),
            title: title.to_string(),
            artists: artist_names,
            album: album.map_or_else(String::new, |a| a.name.clone()),
            art_url: thumb.clone(),
            position_secs: pb.position,
            duration_secs: duration,
            volume: pb.volume,
            can_next,
            can_prev,
            loop_status: match pb.repeat {
                RepeatMode::None => "None",
                RepeatMode::All => "Playlist",
                RepeatMode::One => "Track",
            }
            .to_string(),
            shuffle: pb.shuffled,
        };

        let payload = json!({
            "state": state,
            "videoId": video_id,
            "title": title,
            "artist": artist,
            "artists": artists,
            "album": album,
            "thumb": thumb,
            "position": pb.position,
            "duration": duration,
            "at": pb.at_ms,
            "playing": pb.playing,
            "buffering": pb.buffering,
            "ended": pb.ended,
            "volume": pb.volume,
            "muted": pb.muted,
            "repeat": pb.repeat,
            "shuffle": pb.shuffled,
            "like": like,
            "audioItag": pb.audio_itag,
            "offline": pb.offline_playing,
            "index": q.index,
            "queueLength": q.items.len(),
            "canNext": can_next,
            "canPrev": can_prev,
        });
        (payload, mpris)
    }

    fn format_queue(&self, st: &EngineState) -> Value {
        let mut raw = json!({
            "items": st.queue.items,
            "automix": [],
            "index": st.queue.index,
            "more": !st.queue.continuation.is_empty(),
            "version": st.queue.version,
        });
        self.art.rewrite_json(&mut raw);
        raw
    }

    async fn build_queue_json(&self) -> Value {
        let st = self.state.read().await;
        self.format_queue(&st)
    }

    async fn broadcast_player(&self) {
        let (payload, mpris_state) = {
            let st = self.state.read().await;
            self.format_player_and_mpris(&st)
        };
        self.emit("player", payload);
        if let Some(handle) = self.runtime.lock().await.mpris.clone() {
            handle.update(mpris_state);
        }
    }

    async fn broadcast_queue(&self) {
        let payload = self.build_queue_json().await;
        self.emit("queue", payload);
    }

    async fn set_engine_status(&self, status: EngineStatus, error: &str) {
        let snap = {
            let mut st = self.state.write().await;
            st.engine.status = status;
            st.engine.error = error.to_string();
            st.engine.clone()
        };
        self.emit("engine", serde_json::to_value(&snap).unwrap_or(json!({})));
    }

    fn emit(&self, event: &str, data: Value) {
        let _ = self.events_tx.send(BroadcastMsg {
            event: event.to_string(),
            data,
        });
    }
}

pub(super) fn cache_track_likes_in(like_cache: &mut HashMap<String, String>, tracks: &[Track]) {
    for t in tracks {
        if !t.video_id.is_empty()
            && let Some(ls) = t.like_status.as_deref()
            && !ls.is_empty()
        {
            like_cache.insert(t.video_id.clone(), ls.to_string());
        }
    }
}
