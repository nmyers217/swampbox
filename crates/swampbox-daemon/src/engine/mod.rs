#![allow(clippy::cast_possible_wrap)]

mod handlers;
mod persistence;
mod queue;

use std::collections::HashMap;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use serde_json::{Value, json};
use swampbox_core::config::{DaemonTuning, Paths, pick_browser};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::{
    AccountChannel, AccountSnapshot, EngineSnapshot, EngineStatus, EqConfig, RepeatMode,
    StartConfig, Track, TrackRef, TransportAction,
};
use swampbox_core::protocol::{Command, PlayArgs, QueueAddArgs};
use tokio::sync::{Mutex, Notify, RwLock, broadcast, oneshot};
use tokio::task::JoinHandle;
use tracing::{info, warn};

use self::queue::{QueueState, shuffle_slice};
use crate::art::ArtCache;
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

#[derive(Debug, Clone)]
pub struct EngineController {
    paths: Paths,
    tuning: DaemonTuning,
    art: ArtCache,
    events_tx: broadcast::Sender<BroadcastMsg>,
    auth: AuthStore,
    innertube: InnerTube,
    streams: StreamResolver,
    offline: OfflineStore,
    engine_snap: Arc<RwLock<EngineSnapshot>>,
    account_snap: Arc<RwLock<AccountSnapshot>>,
    channels: Arc<RwLock<Vec<AccountChannel>>>,
    start_cfg: Arc<RwLock<StartConfig>>,
    queue: Arc<RwLock<QueueState>>,
    playback: Arc<RwLock<PlaybackState>>,
    runtime: Arc<Mutex<RuntimeHandles>>,
    viz_subscribers: Arc<AtomicUsize>,
    viz_notify: Arc<Notify>,
}

impl EngineController {
    pub fn new(
        paths: Paths,
        tuning: DaemonTuning,
        art: ArtCache,
        events_tx: broadcast::Sender<BroadcastMsg>,
    ) -> Self {
        let http = reqwest::Client::builder()
            .pool_idle_timeout(Duration::from_secs(60))
            .build()
            .unwrap_or_else(|_| reqwest::Client::new());
        let auth = AuthStore::load(paths.data_dir.join("session.json"));
        let innertube = InnerTube::new(http.clone(), auth.clone());
        let ejs = EjsSolver::new(&paths.cache_dir);
        let streams = StreamResolver::new(http.clone(), auth.clone(), ejs);
        let offline = OfflineStore::new(
            &paths.offline_cache_dir,
            tuning.offline_cache_max_bytes,
            tuning.offline_download_concurrency,
            http,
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
            art,
            events_tx,
            auth,
            innertube,
            streams,
            offline,
            engine_snap: Arc::new(RwLock::new(engine_snap)),
            account_snap: Arc::new(RwLock::new(AccountSnapshot::default())),
            channels: Arc::new(RwLock::new(Vec::new())),
            start_cfg: Arc::new(RwLock::new(StartConfig::default())),
            queue: Arc::new(RwLock::new(QueueState::default())),
            playback: Arc::new(RwLock::new(PlaybackState::default())),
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

    pub fn current_pid(&self) -> u32 {
        std::process::id()
    }

    pub async fn set_start_config(&self, config: StartConfig) {
        if let Some(vol) = config.start_volume.as_percent() {
            let mut pb = self.playback.write().await;
            pb.volume = vol;
            drop(pb);
            let _ = self.send_player(PlayerCmd::SetVolume(vol)).await;
        }
        let _ = self
            .send_player(PlayerCmd::SetNormalizeLoudness(config.normalize_loudness))
            .await;
        let _ = self
            .send_player(PlayerCmd::SetCrossfade(config.crossfade_secs.min(12)))
            .await;
        let _ = self
            .send_player(PlayerCmd::SetTrimSilence(config.trim_silence))
            .await;
        self.offline
            .set_max_bytes(config.offline_max_mb.saturating_mul(1024 * 1024));
        *self.start_cfg.write().await = config;
    }

    pub async fn hello_payload(&self) -> Value {
        let engine = self.engine_snap.read().await.clone();
        let account = self.account_snap.read().await.clone();
        let channels = self.channels.read().await.clone();
        let player = self.build_player_json().await;
        let queue = self.build_queue_json().await;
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

    pub fn engine_version(&self) -> Value {
        json!({
            "version": ENGINE_VERSION,
            "backend": "native-rust-pipewire",
            "chromium": false,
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
                    && let Err(e) = this.auth.rotate_cookies(this.innertube.http()).await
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
                return Ok(self.engine_snap.read().await.clone());
            }
        }

        self.set_engine_status(EngineStatus::Starting, "").await;

        let (player, mut player_rx) = AudioPlayer::spawn()?;
        let initial_vol = self.playback.read().await.volume;
        let initial_muted = self.playback.read().await.muted;
        let initial_eq = self.playback.read().await.eq.clone();
        let (initial_normalize, initial_crossfade, initial_trim) = {
            let cfg = self.start_cfg.read().await;
            (
                cfg.normalize_loudness,
                cfg.crossfade_secs.min(12),
                cfg.trim_silence,
            )
        };
        let _ = player.send(PlayerCmd::SetVolume(initial_vol));
        let _ = player.send(PlayerCmd::SetMuted(initial_muted));
        let _ = player.send(PlayerCmd::SetEq(initial_eq));
        let _ = player.send(PlayerCmd::SetNormalizeLoudness(initial_normalize));
        let _ = player.send(PlayerCmd::SetCrossfade(initial_crossfade));
        let _ = player.send(PlayerCmd::SetTrimSilence(initial_trim));

        let mpris_pair = MprisHandle::start().await;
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
        let viz_playback = Arc::clone(&self.playback);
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
                    let pb = viz_playback.read().await;
                    pb.playing && !pb.buffering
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
        Ok(self.engine_snap.read().await.clone())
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
            let mut pb = self.playback.write().await;
            pb.playing = false;
            pb.buffering = false;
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
        let configured = self.start_cfg.read().await.browser.clone();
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
                        let _ = this.auth.rotate_cookies(this.innertube.http()).await;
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

    pub async fn switch_brand_account(&self) -> Result<Value> {
        let channels = self.list_accounts().await?;
        Ok(json!({ "accounts": channels }))
    }

    pub async fn list_accounts(&self) -> Result<Vec<AccountChannel>> {
        if !self.auth.is_signed_in().await {
            return Ok(Vec::new());
        }
        let data = self.innertube.get_account_switcher(10).await?;
        let mut list = parse::parse_account_channels(&data);
        let active_page = self.auth.page_id().await.unwrap_or_default();
        for ch in &mut list {
            ch.selected = ch.page_id == active_page;
            if !ch.avatar.is_empty()
                && let Some(proxied) = self.art.proxy_url(&ch.avatar)
            {
                ch.avatar = proxied;
            }
        }
        *self.channels.write().await = list.clone();
        self.emit("channels", serde_json::to_value(&list).unwrap_or(json!([])));
        Ok(list)
    }

    pub async fn select_account(&self, page_id: Option<String>) -> Result<AccountSnapshot> {
        self.auth.set_page_id(page_id).await?;
        self.streams.clear_cache().await;
        let _ = self.send_player(PlayerCmd::Stop).await;
        {
            let mut pb = self.playback.write().await;
            pb.track_loaded = false;
            pb.playing = false;
            pb.buffering = false;
            pb.position = 0.0;
            pb.duration = 0.0;
            pb.like_cache.clear();
        }
        self.queue.write().await.clear();
        self.clear_playback_state();
        self.refresh_account_from_store(false).await;
        self.broadcast_queue().await;
        self.broadcast_player().await;
        Ok(self.account_snap.read().await.clone())
    }

    pub async fn signout(&self) -> Result<()> {
        self.auth.clear().await?;
        self.streams.clear_cache().await;
        self.clear_playback_state();
        let _ = self.send_player(PlayerCmd::Stop).await;
        {
            let mut pb = self.playback.write().await;
            pb.track_loaded = false;
            pb.playing = false;
            pb.buffering = false;
            pb.position = 0.0;
            pb.duration = 0.0;
            pb.like_cache.clear();
        }
        self.queue.write().await.clear();
        *self.account_snap.write().await = AccountSnapshot::default();
        *self.channels.write().await = Vec::new();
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
            *self.account_snap.write().await = empty.clone();
            *self.channels.write().await = Vec::new();
            self.emit("account", serde_json::to_value(&empty).unwrap_or(json!({})));
            self.emit("channels", json!([]));
            return;
        }

        // Discover all channels; only auto-adopt Google's `isSelected` channel on fresh login,
        // never when the user explicitly selected their primary account (`page_id = ""`).
        let mut page_id = self.auth.page_id().await.unwrap_or_default();
        if let Ok(switcher) = self.innertube.get_account_switcher(10).await {
            let mut list = parse::parse_account_channels(&switcher);
            if adopt_default
                && page_id.is_empty()
                && let Some(sel) = list.iter().find(|c| c.selected && !c.page_id.is_empty())
            {
                page_id = sel.page_id.clone();
                let _ = self.auth.set_page_id(Some(page_id.clone())).await;
            }
            for ch in &mut list {
                ch.selected = ch.page_id == page_id;
                if !ch.avatar.is_empty()
                    && let Some(proxied) = self.art.proxy_url(&ch.avatar)
                {
                    ch.avatar = proxied;
                }
            }
            *self.channels.write().await = list.clone();
            self.emit("channels", serde_json::to_value(&list).unwrap_or(json!([])));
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

        *self.account_snap.write().await = snap.clone();
        self.emit("account", serde_json::to_value(&snap).unwrap_or(json!({})));
    }

    /// Dispatch playback and InnerTube operations natively in pure Rust.
    pub async fn execute(&self, cmd: Command) -> Result<Value> {
        let mut out = match cmd {
            Command::EqSet { eq } => {
                self.playback.write().await.eq = eq.clone();
                let _ = self.send_player(PlayerCmd::SetEq(eq)).await;
                self.save_playback_state().await;
                return Ok(json!({ "applied": true, "built": true }));
            }
            Command::State => self.build_player_json().await,
            Command::Transport { action } => {
                self.handle_transport(action).await?;
                json!({ "ok": true })
            }
            Command::Seek { seconds } => {
                {
                    let mut pb = self.playback.write().await;
                    pb.position = if pb.duration > 0.0 {
                        seconds.clamp(0.0, pb.duration)
                    } else {
                        seconds.max(0.0)
                    };
                    pb.at_ms = now_ms();
                }
                self.send_player(PlayerCmd::Seek(seconds)).await?;
                self.broadcast_player().await;
                self.save_playback_state().await;
                json!({ "seconds": seconds })
            }
            Command::Volume { level } => {
                self.playback.write().await.volume = level;
                self.send_player(PlayerCmd::SetVolume(level)).await?;
                self.broadcast_player().await;
                self.save_playback_state().await;
                json!({ "volume": level })
            }
            Command::Mute { muted } => {
                self.playback.write().await.muted = muted;
                self.send_player(PlayerCmd::SetMuted(muted)).await?;
                self.broadcast_player().await;
                self.save_playback_state().await;
                json!({ "muted": muted })
            }
            Command::Repeat { mode } => {
                self.playback.write().await.repeat = mode;
                self.invalidate_prefetch().await;
                self.broadcast_player().await;
                json!({ "repeat": mode })
            }
            Command::Shuffle => {
                self.handle_shuffle().await?;
                json!({ "shuffled": true })
            }
            Command::Play { args, is_radio } => self.handle_play(args, is_radio).await?,
            Command::Search {
                q,
                filter,
                continuation,
            } => {
                self.handle_search(&q, filter, continuation.as_deref())
                    .await?
            }
            Command::Suggest { q } => self.handle_suggest(&q).await?,
            Command::Browse { id, continuation } => {
                self.handle_browse(&id, continuation.as_deref()).await?
            }
            Command::Home => self.handle_home().await?,
            Command::Library { section } => self.handle_library(section).await?,
            Command::Queue => self.build_queue_json().await,
            Command::QueueAdd(args) => self.handle_queue_add(args).await?,
            Command::QueueMove { from, to } => self.handle_queue_move(from, to).await?,
            Command::QueueRemove { index } => self.handle_queue_remove(index).await?,
            Command::QueueJump { index } => {
                self.play_index(index).await?;
                json!({ "jumped": true })
            }
            Command::QueueMore => self.handle_queue_more().await?,
            Command::Like { video_id, status } => self.handle_like(&video_id, status).await?,
            Command::Lyrics { video_id } => self.handle_lyrics(&video_id).await?,
            Command::PlaylistCreate { title, video_ids } => {
                self.handle_playlist_create(&title, &video_ids).await?
            }
            Command::PlaylistOptions { video_id } => {
                self.handle_playlist_options(&video_id).await?
            }
            Command::PlaylistAdd {
                playlist_id,
                video_id,
                force,
            } => {
                self.handle_playlist_add(&playlist_id, &video_id, force)
                    .await?
            }
            Command::AccountInfo => self.handle_account_info().await?,
            Command::OfflineStatus => self.offline.snapshot_json().await,
            Command::OfflinePin(args) => self.handle_offline_pin(*args).await?,
            Command::OfflineUnpin(args) => self.handle_offline_unpin(args).await?,
            Command::OfflinePlay(args) => self.handle_offline_play(args).await?,
            Command::OfflineClear => self.offline.clear_all().await?,
            _ => {
                return Err(SwampboxError::new(
                    ErrorCode::UnknownOp,
                    "unhandled command",
                ));
            }
        };

        self.art.rewrite_json(&mut out);
        Ok(out)
    }

    async fn handle_transport(&self, action: TransportAction) -> Result<()> {
        match action {
            TransportAction::Play => {
                let (loaded, ended, saved_pos) = {
                    let pb = self.playback.read().await;
                    (pb.track_loaded, pb.ended, pb.position)
                };
                if !loaded || ended {
                    let cur = self.queue.read().await.index;
                    if cur >= 0 {
                        let start_at = if ended { 0.0 } else { saved_pos };
                        self.play_index_at(cur as usize, start_at).await?;
                        return Ok(());
                    }
                }
                self.send_player(PlayerCmd::SetPaused(false)).await?;
            }
            TransportAction::Pause => {
                self.send_player(PlayerCmd::SetPaused(true)).await?;
                self.save_playback_state().await;
            }
            TransportAction::Toggle => {
                let (currently_playing, loaded, ended, saved_pos) = {
                    let pb = self.playback.read().await;
                    (pb.playing, pb.track_loaded, pb.ended, pb.position)
                };
                if !currently_playing && (!loaded || ended) {
                    let cur = self.queue.read().await.index;
                    if cur >= 0 {
                        let start_at = if ended { 0.0 } else { saved_pos };
                        self.play_index_at(cur as usize, start_at).await?;
                        return Ok(());
                    }
                }
                self.send_player(PlayerCmd::SetPaused(currently_playing))
                    .await?;
                if currently_playing {
                    self.save_playback_state().await;
                }
            }
            TransportAction::Next => {
                self.advance_queue(1).await?;
            }
            TransportAction::Previous => {
                let pos = self.playback.read().await.position;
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
        let mut q = self.queue.write().await;
        if q.items.len() <= 2 {
            return Ok(());
        }
        q.shuffle_tail(now_ms());
        drop(q);
        self.playback.write().await.shuffled = true;
        self.invalidate_prefetch().await;
        self.broadcast_queue().await;
        self.broadcast_player().await;
        Ok(())
    }

    async fn handle_play(&self, args: PlayArgs, is_radio: bool) -> Result<Value> {
        let video_id = args.video_id.as_deref().unwrap_or("");
        let mut playlist_id = args.playlist_id.unwrap_or_default();
        let params = args.params.as_deref().unwrap_or("");
        let shuffle = args.shuffle;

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

        self.cache_track_likes(&watch.queue).await;
        if !watch.like_status.is_empty() && !watch.queue[start_idx].video_id.is_empty() {
            self.playback.write().await.like_cache.insert(
                watch.queue[start_idx].video_id.clone(),
                watch.like_status.clone(),
            );
        }

        {
            let mut q = self.queue.write().await;
            q.items = watch.queue;
            q.index = start_idx as i64;
            q.continuation = watch.continuation;
            q.playlist_id = playlist_id;
            q.version += 1;
        }
        self.playback.write().await.shuffled = shuffle;

        self.play_index(start_idx).await?;
        Ok(self.build_player_json().await)
    }

    async fn play_index(&self, index: usize) -> Result<()> {
        self.play_index_at(index, 0.0).await
    }

    async fn play_index_at(&self, index: usize, seek_secs: f64) -> Result<()> {
        let (track, next_vid) = {
            let mut q = self.queue.write().await;
            if index >= q.items.len() {
                return Err(SwampboxError::bad_args("queue index out of range"));
            }
            q.index = index as i64;
            let track = q.items[index].clone();
            let next_vid = q
                .items
                .get(index + 1)
                .map(|t| t.video_id.clone())
                .filter(|v| !v.is_empty());
            (track, next_vid)
        };

        let video_id = track.video_id;
        if video_id.is_empty() {
            return Err(SwampboxError::bad_args("track missing videoId"));
        }

        {
            let mut pb = self.playback.write().await;
            pb.buffering = true;
            pb.ended = false;
            pb.position = seek_secs.max(0.0);
            pb.at_ms = now_ms();
            pb.prefetched_next = None;
        }
        self.broadcast_queue().await;
        self.broadcast_player().await;

        let (resolved, is_offline) = match self.offline.get_playable(&video_id).await {
            Some(local) => (local, true),
            None => (self.streams.resolve(&video_id).await?, false),
        };

        // Fill in missing metadata from `/player` if track was played by raw videoId.
        {
            let mut q = self.queue.write().await;
            if let Some(slot) = q.items.get_mut(index) {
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
        }

        {
            let mut pb = self.playback.write().await;
            pb.audio_itag = resolved.itag.to_string();
            pb.offline_playing = is_offline;
            if resolved.duration_secs > 0.0 {
                pb.duration = resolved.duration_secs;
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
        self.playback.write().await.track_loaded = true;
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
            let q = self.queue.read().await;
            let len = q.items.len() as i64;
            if len == 0 {
                return Ok(());
            }
            let repeat = self.playback.read().await.repeat;
            let next = q.index + delta;
            let resolved = if next >= 0 && next < len {
                Some(next as usize)
            } else if repeat == RepeatMode::All {
                Some(((next % len) + len) as usize % (len as usize))
            } else {
                None
            };
            let near_end = next >= len - 2 && !q.continuation.is_empty();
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
            self.playback.write().await.ended = true;
            self.playback.write().await.playing = false;
            self.broadcast_player().await;
        }
        Ok(())
    }

    async fn invalidate_prefetch(&self) {
        self.playback.write().await.prefetched_next = None;
        let _ = self.send_player(PlayerCmd::ClearPrefetch).await;
    }

    async fn maybe_prefetch_next(&self, position: f64, duration: f64) {
        let xfade = self.start_cfg.read().await.crossfade_secs.min(12);
        let lead_secs = PREFETCH_LEAD_SECS.max(f64::from(xfade) + 8.0);
        if duration <= 0.0 || (duration - position) > lead_secs {
            return;
        }
        let target = {
            let q = self.queue.read().await;
            let repeat = self.playback.read().await.repeat;
            q.next_track_target(repeat)
        };
        let Some((next_idx, next_vid)) = target else {
            return;
        };
        {
            let mut pb = self.playback.write().await;
            if pb.prefetched_next.as_ref() == Some(&(next_idx, next_vid.clone())) {
                return;
            }
            pb.prefetched_next = Some((next_idx, next_vid.clone()));
        }

        let this = self.clone();
        tokio::spawn(async move {
            let resolved_res = match this.offline.get_playable(&next_vid).await {
                Some(local) => Ok(local),
                None => this.streams.resolve(&next_vid).await,
            };
            match resolved_res {
                Ok(resolved) => {
                    let still_target = this.playback.read().await.prefetched_next.as_ref()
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
                    let mut pb = this.playback.write().await;
                    if pb.prefetched_next.as_ref() == Some(&(next_idx, next_vid)) {
                        pb.prefetched_next = None;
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
                    let mut pb = self.playback.write().await;
                    let now = now_ms();
                    pb.playing = playing;
                    pb.buffering = buffering;
                    pb.position = position;
                    if duration > 0.0 {
                        pb.duration = duration;
                    }
                    pb.at_ms = now;
                    let save = if playing
                        && now.saturating_sub(pb.last_saved_ms) >= STATE_SAVE_INTERVAL_MS
                    {
                        pb.last_saved_ms = now;
                        true
                    } else {
                        false
                    };
                    (save, pb.duration)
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
                let (next_idx, need_more, following_vid) = {
                    let mut q = self.queue.write().await;
                    let repeat = self.playback.read().await.repeat;
                    let expected = q.next_track_target(repeat);
                    let target_idx = match expected {
                        Some((idx, vid)) if vid == video_id => Some(idx),
                        _ => q.items.iter().position(|t| t.video_id == video_id),
                    };
                    if let Some(idx) = target_idx {
                        q.index = idx as i64;
                        if let Some(slot) = q.items.get_mut(idx)
                            && slot.duration <= 0.0
                            && duration > 0.0
                        {
                            slot.duration = duration;
                        }
                        let len = q.items.len() as i64;
                        let near_end = (idx as i64 + 1) >= len - 2 && !q.continuation.is_empty();
                        let next_after = q.next_track_target(repeat).map(|(_, v)| v);
                        (Some(idx), near_end, next_after)
                    } else {
                        (None, false, None)
                    }
                };

                let is_offline = self.offline.is_cached(&video_id).await;
                {
                    let mut pb = self.playback.write().await;
                    pb.position = 0.0;
                    if duration > 0.0 {
                        pb.duration = duration;
                    }
                    pb.playing = true;
                    pb.buffering = false;
                    pb.ended = false;
                    pb.track_loaded = true;
                    pb.offline_playing = is_offline;
                    pb.at_ms = now_ms();
                    pb.prefetched_next = None;
                }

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
                let repeat = self.playback.read().await.repeat;
                if repeat == RepeatMode::One {
                    let cur = self.queue.read().await.index;
                    if cur >= 0 {
                        let _ = self.play_index(cur as usize).await;
                    }
                } else {
                    let _ = self.advance_queue(1).await;
                }
            }
            PlayerEvent::StreamExpired { position, reason } => {
                warn!("stream URL expired at {position:.1}s ({reason}); attempting auto-heal");
                let (cur_idx, vid) = {
                    let q = self.queue.read().await;
                    let idx = usize::try_from(q.index).ok();
                    let vid = q.current_video_id();
                    (idx, vid)
                };

                if let (Some(idx), Some(vid)) = (cur_idx, vid) {
                    self.streams.invalidate(&vid).await;
                    let now = now_ms();
                    let can_heal = {
                        let mut pb = self.playback.write().await;
                        let allowed = pb.last_heal_vid != vid
                            || now.saturating_sub(pb.last_heal_ms) >= STREAM_HEAL_COOLDOWN_MS;
                        if allowed {
                            pb.last_heal_vid.clone_from(&vid);
                            pb.last_heal_ms = now;
                        }
                        allowed
                    };

                    if can_heal {
                        info!(
                            "re-resolving expired stream for {vid} and resuming at {position:.1}s"
                        );
                        if let Err(e) = self.play_index_at(idx, position).await {
                            warn!("stream auto-heal failed for {vid}: {e}");
                            let mut pb = self.playback.write().await;
                            pb.track_loaded = false;
                            pb.playing = false;
                            pb.buffering = false;
                            drop(pb);
                            self.broadcast_player().await;
                        }
                        return;
                    }
                    warn!("skipping stream auto-heal for {vid} (cooldown active)");
                }

                let mut pb = self.playback.write().await;
                pb.track_loaded = false;
                pb.playing = false;
                pb.buffering = false;
                drop(pb);
                self.broadcast_player().await;
            }
            PlayerEvent::Error(msg) => {
                warn!("audio playback error: {msg}");
                // Invalidate cached URL in case it expired and advance or report.
                if let Some(vid) = self.current_video_id().await {
                    self.streams.invalidate(&vid).await;
                }
                let mut pb = self.playback.write().await;
                pb.track_loaded = false;
                pb.playing = false;
                pb.buffering = false;
                drop(pb);
                self.broadcast_player().await;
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
                let cur = self.playback.read().await.position;
                let _ = self
                    .send_player(PlayerCmd::Seek((cur + delta).max(0.0)))
                    .await;
            }
            MprisCommand::SetPositionSecs(secs) => {
                let _ = self.send_player(PlayerCmd::Seek(secs.max(0.0))).await;
            }
            MprisCommand::SetVolume(vol) => {
                self.playback.write().await.volume = vol;
                let _ = self.send_player(PlayerCmd::SetVolume(vol)).await;
                self.broadcast_player().await;
            }
        }
    }

    async fn handle_queue_add(&self, args: QueueAddArgs) -> Result<Value> {
        let mut body = serde_json::Map::new();
        if let Some(vid) = args.video_id {
            body.insert("videoIds".into(), json!([vid]));
        }
        if let Some(pid) = args.playlist_id {
            body.insert("playlistId".into(), Value::String(pid));
        }

        let res = self
            .innertube
            .call("music/get_queue", Value::Object(body), 15)
            .await?;
        let entries = parse::parse_queue_entries(&res);
        self.cache_track_likes(&entries).await;
        let added = self.queue.write().await.add(entries, args.mode);
        if added > 0 {
            self.invalidate_prefetch().await;
            self.broadcast_queue().await;
            self.broadcast_player().await;
        }
        Ok(json!({ "added": added }))
    }

    async fn handle_queue_move(&self, from: usize, to: usize) -> Result<Value> {
        let moved = self.queue.write().await.move_item(from, to)?;
        if moved {
            self.invalidate_prefetch().await;
            self.broadcast_queue().await;
            self.broadcast_player().await;
        }
        Ok(json!({ "moved": moved }))
    }

    async fn handle_queue_remove(&self, index: usize) -> Result<Value> {
        self.queue.write().await.remove(index)?;
        self.invalidate_prefetch().await;
        self.broadcast_queue().await;
        self.broadcast_player().await;
        Ok(json!({ "removed": true }))
    }

    async fn handle_queue_more(&self) -> Result<Value> {
        let cont = self.queue.read().await.continuation.clone();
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
        self.cache_track_likes(&entries).await;
        let added = entries.len();
        {
            let mut q = self.queue.write().await;
            q.items.extend(entries);
            q.continuation = next_cont;
            q.version += 1;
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
        self.queue.read().await.current_video_id()
    }

    async fn build_player_json(&self) -> Value {
        self.build_player_and_mpris().await.0
    }

    async fn build_player_and_mpris(&self) -> (Value, MprisState) {
        let q = self.queue.read().await;
        let pb = self.playback.read().await;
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

    async fn build_queue_json(&self) -> Value {
        let q = self.queue.read().await;
        let mut raw = json!({
            "items": q.items,
            "automix": [],
            "index": q.index,
            "more": !q.continuation.is_empty(),
            "version": q.version,
        });
        self.art.rewrite_json(&mut raw);
        raw
    }

    async fn broadcast_player(&self) {
        let (payload, mpris_state) = self.build_player_and_mpris().await;
        self.emit("player", payload);
        if let Some(handle) = self.runtime.lock().await.mpris.clone() {
            handle.update(mpris_state).await;
        }
    }

    async fn broadcast_queue(&self) {
        let payload = self.build_queue_json().await;
        self.emit("queue", payload);
    }

    async fn set_engine_status(&self, status: EngineStatus, error: &str) {
        let snap = {
            let mut guard = self.engine_snap.write().await;
            guard.status = status;
            guard.error = error.to_string();
            guard.clone()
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

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_millis() as u64)
}
