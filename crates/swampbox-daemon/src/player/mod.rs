mod decoder;
mod demux;
mod dsp;
mod http_source;
mod pipewire;
mod ring;
mod visualizer;

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, mpsc as std_mpsc};
use std::thread;
use std::time::{Duration, Instant};

use log::{debug, info, warn};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::EqConfig;
use tokio::runtime::Handle as TokioHandle;
use tokio::sync::mpsc;

use self::decoder::ActiveTrack;
use self::dsp::{DspParams, loudness_norm_gain, mix_crossfade_frames};
use self::http_source::{CancelToken, TrackErr};
use self::pipewire::PipeWireOut;
pub use self::visualizer::{VisualizerAnalyzer, VisualizerFrame, VisualizerTap};
use crate::http::HttpClient;
use crate::trim_heap;

/// Release the PipeWire playback stream after this much continuous pause/idle time so the
/// daemon drops back to its idle memory/thread/FD footprint and stops holding an audio node.
const PIPEWIRE_IDLE_RELEASE: Duration = Duration::from_secs(300);

#[derive(Debug, Clone)]
pub enum PlayerCmd {
    LoadUrl {
        video_id: String,
        url: String,
        user_agent: String,
        start_paused: bool,
        seek_secs: f64,
        loudness_db: Option<f64>,
    },
    PrefetchNext {
        video_id: String,
        url: String,
        user_agent: String,
        loudness_db: Option<f64>,
    },
    ClearPrefetch,
    SetPaused(bool),
    Seek(f64),
    SetVolume(u8),
    SetMuted(bool),
    SetEq(EqConfig),
    SetNormalizeLoudness(bool),
    SetCrossfade(u8),
    SetTrimSilence(bool),
    Stop,
    Shutdown,
}

#[derive(Debug, Clone)]
pub enum PlayerEvent {
    State {
        playing: bool,
        buffering: bool,
        position: f64,
        duration: f64,
    },
    GaplessTransition {
        video_id: String,
        duration: f64,
    },
    Ended,
    StreamExpired {
        position: f64,
        reason: String,
    },
    Error(String),
}

#[derive(Debug, Clone)]
pub struct AudioPlayer {
    cmd_tx: std_mpsc::Sender<PlayerCmd>,
    active_cancel: Arc<Mutex<CancelToken>>,
    load_gen: Arc<AtomicU64>,
    seek_epoch: Arc<AtomicU64>,
    viz_tap: Arc<VisualizerTap>,
}

impl AudioPlayer {
    pub fn spawn(client: HttpClient) -> Result<(Self, mpsc::UnboundedReceiver<PlayerEvent>)> {
        let rt_handle = TokioHandle::current();
        let (cmd_tx, cmd_rx) = std_mpsc::channel::<PlayerCmd>();
        let (evt_tx, evt_rx) = mpsc::unbounded_channel::<PlayerEvent>();
        let active_cancel = Arc::new(Mutex::new(CancelToken::new()));
        let load_gen = Arc::new(AtomicU64::new(0));
        let seek_epoch = Arc::new(AtomicU64::new(0));
        let viz_tap = Arc::new(VisualizerTap::new());

        let active_cancel_t = Arc::clone(&active_cancel);
        let load_gen_t = Arc::clone(&load_gen);
        let seek_epoch_t = Arc::clone(&seek_epoch);
        let viz_tap_t = Arc::clone(&viz_tap);

        thread::Builder::new()
            .name("swampbox-audio".to_string())
            .spawn(move || {
                PlayerState::new(
                    client,
                    cmd_rx,
                    evt_tx,
                    rt_handle,
                    active_cancel_t,
                    load_gen_t,
                    seek_epoch_t,
                    viz_tap_t,
                )
                .run();
            })
            .map_err(|e| {
                SwampboxError::new(ErrorCode::AudioFailed, format!("audio thread: {e}"))
            })?;

        info!("native Rust audio player spawned (WebM/MP4 + libopus/fdk-aac + PipeWire)");

        Ok((
            Self {
                cmd_tx,
                active_cancel,
                load_gen,
                seek_epoch,
                viz_tap,
            },
            evt_rx,
        ))
    }

    pub fn visualizer_tap(&self) -> Arc<VisualizerTap> {
        Arc::clone(&self.viz_tap)
    }

    pub fn send(&self, cmd: PlayerCmd) -> Result<()> {
        if matches!(
            cmd,
            PlayerCmd::LoadUrl { .. } | PlayerCmd::Stop | PlayerCmd::Shutdown
        ) {
            self.load_gen.fetch_add(1, Ordering::Release);
            if let Ok(guard) = self.active_cancel.lock() {
                guard.cancel();
            }
        }
        if matches!(cmd, PlayerCmd::Seek(_) | PlayerCmd::LoadUrl { .. }) {
            self.seek_epoch.fetch_add(1, Ordering::Release);
        }
        self.cmd_tx.send(cmd).map_err(|_| {
            SwampboxError::new(ErrorCode::AudioFailed, "audio player thread is not running")
        })
    }
}

struct PrefetchedTrack {
    video_id: String,
    track: ActiveTrack,
    loudness_db: Option<f64>,
    cancel: CancelToken,
}

struct PendingTransition {
    boundary_frames: u64,
    old_duration: f64,
    old_seek_base: f64,
    old_sample_rate: u32,
    new_video_id: String,
    new_loudness_db: Option<f64>,
    new_duration: f64,
}

impl PendingTransition {
    fn new(pw: &PipeWireOut, old: &ActiveTrack, next: &PrefetchedTrack) -> Self {
        let buffered_frames = (pw.shared.ring.available_read() / 2) as u64;
        let boundary_frames = pw
            .shared
            .played_frames
            .load(Ordering::Relaxed)
            .saturating_add(buffered_frames);
        Self {
            boundary_frames,
            old_duration: old.duration_secs,
            old_seek_base: old.seek_base_secs,
            old_sample_rate: old.sample_rate,
            new_video_id: next.video_id.clone(),
            new_loudness_db: next.loudness_db,
            new_duration: next.track.duration_secs,
        }
    }
}

struct ActiveCrossfade {
    outgoing: ActiveTrack,
    total_frames: u64,
    mixed_frames: u64,
    out_rel_gain: f32,
}

struct DspSettings {
    volume: u8,
    muted: bool,
    eq: EqConfig,
    normalize_loudness: bool,
    track_loudness_db: Option<f64>,
}

impl DspSettings {
    fn new() -> Self {
        Self {
            volume: 80,
            muted: false,
            eq: EqConfig::default(),
            normalize_loudness: true,
            track_loudness_db: None,
        }
    }

    fn build(&self, sample_rate: u32) -> DspParams {
        DspParams::build(
            &self.eq,
            self.volume,
            self.muted,
            self.track_loudness_db,
            self.normalize_loudness,
            sample_rate,
        )
    }

    fn apply(&self, pw_out: Option<&PipeWireOut>) {
        if let Some(pw) = pw_out {
            pw.update_dsp(self.build(pw.sample_rate));
        }
    }
}

struct PrefetchSlot {
    cancel: Option<CancelToken>,
    in_flight_vid: Option<String>,
    ready: Option<PrefetchedTrack>,
}

impl PrefetchSlot {
    fn new() -> Self {
        Self {
            cancel: None,
            in_flight_vid: None,
            ready: None,
        }
    }

    fn drain(&mut self, rx: &std_mpsc::Receiver<PrefetchedTrack>) {
        while let Ok(item) = rx.try_recv() {
            if !item.cancel.is_cancelled() {
                debug!(
                    "prefetched next track ready: {} ({} Hz, {:.1}s)",
                    item.video_id, item.track.sample_rate, item.track.duration_secs
                );
                self.in_flight_vid = None;
                self.ready = Some(item);
            }
        }
    }

    fn clear(&mut self, cancel_active: bool) {
        if let Some(tok) = self.cancel.take()
            && cancel_active
        {
            tok.cancel();
        }
        self.in_flight_vid = None;
        self.ready = None;
    }

    fn take_ready(&mut self) -> Option<PrefetchedTrack> {
        let item = self.ready.take()?;
        self.cancel = None;
        Some(item)
    }
}

fn pos_dur(pw: &PipeWireOut, seek_base: f64, dur: f64, sr: u32) -> (f64, f64) {
    let p = seek_base + pw.shared.played_frames.load(Ordering::Relaxed) as f64 / f64::from(sr);
    (if dur > 0.0 { p.min(dur) } else { p }, dur)
}

fn push_pending_pcm(track: &mut ActiveTrack, pw: &PipeWireOut) -> usize {
    let pushed = pw.shared.ring.push(track.pending());
    track.consume_pending(pushed);
    pushed
}

struct PlayerState {
    client: HttpClient,
    cmd_rx: std_mpsc::Receiver<PlayerCmd>,
    evt_tx: mpsc::UnboundedSender<PlayerEvent>,
    rt_handle: TokioHandle,
    active_cancel: Arc<Mutex<CancelToken>>,
    load_gen: Arc<AtomicU64>,
    seek_epoch: Arc<AtomicU64>,
    viz_tap: Arc<VisualizerTap>,

    pw_out: Option<PipeWireOut>,
    active: Option<ActiveTrack>,
    cur_cancel: CancelToken,
    paused: bool,
    paused_since: Option<Instant>,
    paused_resume_pos: Option<f64>,
    dsp_cfg: DspSettings,
    crossfade_secs: u8,
    trim_silence: bool,
    active_crossfade: Option<ActiveCrossfade>,
    mix_buf: Vec<f32>,
    last_state_emit: Instant,
    applied_seek_epoch: u64,

    prefetch_tx: std_mpsc::Sender<PrefetchedTrack>,
    prefetch_rx: std_mpsc::Receiver<PrefetchedTrack>,
    prefetch: PrefetchSlot,
    pending_transition: Option<PendingTransition>,
}

impl PlayerState {
    #[allow(clippy::too_many_arguments)]
    fn new(
        client: HttpClient,
        cmd_rx: std_mpsc::Receiver<PlayerCmd>,
        evt_tx: mpsc::UnboundedSender<PlayerEvent>,
        rt_handle: TokioHandle,
        active_cancel: Arc<Mutex<CancelToken>>,
        load_gen: Arc<AtomicU64>,
        seek_epoch: Arc<AtomicU64>,
        viz_tap: Arc<VisualizerTap>,
    ) -> Self {
        let (prefetch_tx, prefetch_rx) = std_mpsc::channel();
        Self {
            client,
            cmd_rx,
            evt_tx,
            rt_handle,
            active_cancel,
            load_gen,
            seek_epoch,
            viz_tap,
            pw_out: None,
            active: None,
            cur_cancel: CancelToken::new(),
            paused: true,
            paused_since: None,
            paused_resume_pos: None,
            dsp_cfg: DspSettings::new(),
            crossfade_secs: 0,
            trim_silence: false,
            active_crossfade: None,
            mix_buf: Vec::new(),
            last_state_emit: Instant::now(),
            applied_seek_epoch: 0,
            prefetch_tx,
            prefetch_rx,
            prefetch: PrefetchSlot::new(),
            pending_transition: None,
        }
    }

    fn current_pos_dur(&self) -> (f64, f64) {
        if let (Some(tr), Some(pw)) = (&self.pending_transition, &self.pw_out) {
            return pos_dur(pw, tr.old_seek_base, tr.old_duration, tr.old_sample_rate);
        }
        match (&self.active, &self.pw_out) {
            (Some(t), Some(pw)) => pos_dur(pw, t.seek_base_secs, t.duration_secs, t.sample_rate),
            (Some(t), None) => (t.seek_base_secs, t.duration_secs),
            (None, _) => (0.0, 0.0),
        }
    }

    fn emit_state(&mut self, buffering: bool) {
        let (position, duration) = self.current_pos_dur();
        let _ = self.evt_tx.send(PlayerEvent::State {
            playing: self.active.is_some() && !self.paused && !buffering,
            buffering,
            position,
            duration,
        });
        if !buffering {
            self.last_state_emit = Instant::now();
        }
    }

    fn install_cancel(&mut self, tok: CancelToken) {
        self.cur_cancel = tok;
        if let Ok(mut guard) = self.active_cancel.lock() {
            *guard = self.cur_cancel.clone();
        }
    }

    fn emit_track_err(&self, err: TrackErr, position: f64) {
        if self.cur_cancel.is_cancelled() {
            return;
        }
        let ev = match err {
            TrackErr::Expired(reason) => PlayerEvent::StreamExpired { position, reason },
            TrackErr::Failed(e) => PlayerEvent::Error(e.to_string()),
        };
        let _ = self.evt_tx.send(ev);
    }

    fn reset_playback_buffers(&mut self) {
        self.pending_transition = None;
        self.active_crossfade = None;
        if let Some(pw) = &self.pw_out {
            pw.clear_ring();
        }
    }

    fn abort_track_on_err(&mut self, err: TrackErr, pos: f64) {
        self.emit_track_err(err, pos);
        self.reset_playback_buffers();
        self.active = None;
        self.paused = true;
        self.paused_since = Some(Instant::now());
        self.paused_resume_pos = None;
    }

    fn release_idle_pipewire(&mut self) {
        if self.pw_out.is_none() || (!self.paused && self.active.is_some()) {
            return;
        }
        if self
            .paused_since
            .is_none_or(|t| t.elapsed() < PIPEWIRE_IDLE_RELEASE)
        {
            return;
        }
        let pos = self.current_pos_dur().0;
        self.pending_transition = None;
        self.active_crossfade = None;
        if let Some(track) = &mut self.active {
            track.seek_base_secs = pos;
            self.paused_resume_pos = Some(pos);
        }
        self.pw_out = None;
        self.paused_since = None;
        trim_heap();
        info!("released idle PipeWire playback stream after 5m pause");
    }

    fn activate_track(&mut self, mut track: ActiveTrack, fail_on_prefill_err: Option<f64>) -> bool {
        let sr = track.sample_rate;
        let dsp = self.dsp_cfg.build(sr);
        if self.pw_out.as_ref().is_none_or(|pw| pw.sample_rate != sr) {
            self.pw_out = None;
            match PipeWireOut::open(sr, dsp, self.paused, Arc::clone(&self.viz_tap)) {
                Ok(pw) => self.pw_out = Some(pw),
                Err(e) => {
                    self.active = None;
                    self.paused = true;
                    let _ = self.evt_tx.send(PlayerEvent::Error(e.to_string()));
                    return false;
                }
            }
        } else if let Some(pw) = &self.pw_out {
            pw.clear_ring();
            pw.update_dsp(dsp);
            pw.shared.played_frames.store(0, Ordering::Relaxed);
        }

        if let Some(pw) = &self.pw_out {
            let target_samples = (sr as usize * 2) / 12;
            while pw.shared.ring.available_read() < target_samples
                && !self.cur_cancel.is_cancelled()
            {
                match track.ensure_pcm(self.trim_silence, self.crossfade_secs == 0) {
                    Ok(true) => {
                        if push_pending_pcm(&mut track, pw) == 0 {
                            break;
                        }
                    }
                    Ok(false) => break,
                    Err(err) => {
                        if let Some(pos) = fail_on_prefill_err {
                            self.abort_track_on_err(err, pos);
                            return false;
                        }
                        break;
                    }
                }
            }
            pw.shared.played_frames.store(0, Ordering::Relaxed);
            pw.set_active(!self.paused);
        }

        self.active = Some(track);
        self.paused_since = self.paused.then(Instant::now);
        self.paused_resume_pos = None;
        true
    }

    fn handle_cmd(&mut self, cmd: PlayerCmd) -> bool {
        match cmd {
            PlayerCmd::PrefetchNext {
                video_id,
                url,
                user_agent,
                loudness_db,
            } => {
                if self
                    .prefetch
                    .ready
                    .as_ref()
                    .is_some_and(|p| p.video_id == video_id)
                    || self.prefetch.in_flight_vid.as_deref() == Some(video_id.as_str())
                {
                    return true;
                }
                self.prefetch.clear(true);
                let tok = CancelToken::new();
                self.prefetch.cancel = Some(tok.clone());
                self.prefetch.in_flight_vid = Some(video_id.clone());

                let client = self.client.clone();
                let rt = self.rt_handle.clone();
                let tx = self.prefetch_tx.clone();
                self.rt_handle.spawn_blocking(move || {
                    match ActiveTrack::open(&client, &rt, url, user_agent, tok.clone(), 0.0) {
                        Ok(track) if !tok.is_cancelled() => {
                            let _ = tx.send(PrefetchedTrack {
                                video_id,
                                track,
                                loudness_db,
                                cancel: tok,
                            });
                        }
                        Err(err) if !tok.is_cancelled() => {
                            warn!("next-track prefetch failed for {video_id}: {err:?}");
                        }
                        _ => {}
                    }
                });
            }
            PlayerCmd::ClearPrefetch => self.prefetch.clear(true),
            PlayerCmd::LoadUrl {
                video_id,
                url,
                user_agent,
                start_paused,
                seek_secs,
                loudness_db,
            } => {
                self.prefetch.drain(&self.prefetch_rx);
                let my_load_gen = self.load_gen.load(Ordering::Acquire);
                self.applied_seek_epoch = self.seek_epoch.load(Ordering::Acquire);
                self.reset_playback_buffers();
                self.active = None;
                self.paused = start_paused;
                self.paused_since = start_paused.then(Instant::now);
                self.paused_resume_pos = None;
                self.dsp_cfg.track_loudness_db = loudness_db;

                let reused_pref = (seek_secs <= 0.25
                    && self
                        .prefetch
                        .ready
                        .as_ref()
                        .is_some_and(|p| p.video_id == video_id))
                .then(|| self.prefetch.take_ready())
                .flatten();
                self.prefetch.clear(reused_pref.is_none());

                let open_result = if let Some(pref) = reused_pref {
                    debug!("instant-skip using prefetched track for {video_id}");
                    self.install_cancel(pref.cancel);
                    if self.dsp_cfg.track_loudness_db.is_none() {
                        self.dsp_cfg.track_loudness_db = pref.loudness_db;
                    }
                    Ok(pref.track)
                } else {
                    self.emit_state(true);
                    self.install_cancel(CancelToken::new());
                    ActiveTrack::open(
                        &self.client,
                        &self.rt_handle,
                        url,
                        user_agent,
                        self.cur_cancel.clone(),
                        seek_secs,
                    )
                };

                if my_load_gen != self.load_gen.load(Ordering::Acquire)
                    || self.cur_cancel.is_cancelled()
                {
                    return true;
                }

                match open_result {
                    Ok(track) => {
                        if self.activate_track(track, Some(seek_secs.max(0.0))) {
                            trim_heap();
                            self.emit_state(false);
                        }
                    }
                    Err(err) => self.emit_track_err(err, seek_secs.max(0.0)),
                }
            }
            PlayerCmd::SetPaused(p) => {
                self.paused = p;
                self.paused_since = p.then(Instant::now);
                if !p && self.pw_out.is_none() {
                    if let Some(mut track) = self.active.take() {
                        let resume_pos = self.paused_resume_pos.take();
                        if let Some(pos) = resume_pos {
                            match track.seek(pos) {
                                Ok(_) => {}
                                Err(err @ TrackErr::Expired(_)) => {
                                    self.abort_track_on_err(err, pos);
                                    return true;
                                }
                                Err(TrackErr::Failed(e)) => {
                                    warn!("resume seek after idle release failed: {e}");
                                }
                            }
                        }
                        let fail_pos = resume_pos.unwrap_or(track.seek_base_secs);
                        if !self.activate_track(track, Some(fail_pos)) {
                            return true;
                        }
                    }
                } else if let Some(pw) = &self.pw_out {
                    pw.set_active(!self.paused && self.active.is_some());
                }
                self.emit_state(false);
            }
            PlayerCmd::Seek(secs) => {
                self.applied_seek_epoch = self.seek_epoch.load(Ordering::Acquire);
                self.reset_playback_buffers();
                self.paused_resume_pos = None;
                if let Some(res) = self.active.as_mut().map(|t| t.seek(secs)) {
                    match res {
                        Ok(_) => {
                            if let Some(pw) = &self.pw_out {
                                pw.shared.played_frames.store(0, Ordering::Relaxed);
                                pw.set_active(!self.paused);
                            }
                            self.emit_state(false);
                        }
                        Err(err @ TrackErr::Expired(_)) => {
                            self.abort_track_on_err(err, secs.max(0.0));
                        }
                        Err(TrackErr::Failed(e)) => {
                            warn!("audio seek failed: {e}");
                            if let Some(pw) = &self.pw_out {
                                pw.set_active(!self.paused);
                            }
                        }
                    }
                }
            }
            PlayerCmd::SetVolume(v) => {
                self.dsp_cfg.volume = v.min(100);
                self.dsp_cfg.apply(self.pw_out.as_ref());
            }
            PlayerCmd::SetMuted(m) => {
                self.dsp_cfg.muted = m;
                self.dsp_cfg.apply(self.pw_out.as_ref());
            }
            PlayerCmd::SetEq(new_eq) => {
                self.dsp_cfg.eq = new_eq;
                self.dsp_cfg.apply(self.pw_out.as_ref());
            }
            PlayerCmd::SetNormalizeLoudness(enabled) => {
                self.dsp_cfg.normalize_loudness = enabled;
                self.dsp_cfg.apply(self.pw_out.as_ref());
            }
            PlayerCmd::SetCrossfade(secs) => self.crossfade_secs = secs.min(12),
            PlayerCmd::SetTrimSilence(enabled) => self.trim_silence = enabled,
            PlayerCmd::Stop => {
                self.prefetch.clear(true);
                self.reset_playback_buffers();
                self.pw_out = None;
                self.active = None;
                self.paused = true;
                self.paused_since = None;
                self.paused_resume_pos = None;
                self.dsp_cfg.track_loudness_db = None;
                trim_heap();
                self.emit_state(false);
            }
            PlayerCmd::Shutdown => {
                self.prefetch.clear(true);
                return false;
            }
        }
        true
    }

    fn maybe_start_crossfade(&mut self) {
        if self.crossfade_secs == 0
            || self.active_crossfade.is_some()
            || self.pending_transition.is_some()
        {
            return;
        }
        let (Some(track), Some(pw)) = (&self.active, &self.pw_out) else {
            return;
        };
        if track.decoder_eof
            || track.duration_secs <= 4.0
            || self
                .prefetch
                .ready
                .as_ref()
                .is_none_or(|p| p.track.sample_rate != pw.sample_rate)
        {
            return;
        }
        let effective_fade = f64::from(self.crossfade_secs).min(track.duration_secs * 0.35);
        let remaining = (track.duration_secs - track.decoded_position_secs()).max(0.0);
        if remaining > effective_fade {
            return;
        }

        let next = self.prefetch.take_ready().unwrap();
        let old_track = self.active.take().unwrap();
        let total_frames = (remaining.max(0.5) * f64::from(pw.sample_rate)).round() as u64;
        let out_norm = loudness_norm_gain(
            self.dsp_cfg.track_loudness_db,
            self.dsp_cfg.normalize_loudness,
        );
        let in_norm = loudness_norm_gain(next.loudness_db, self.dsp_cfg.normalize_loudness);
        let out_rel_gain = if in_norm > 1e-4 {
            (out_norm / in_norm).clamp(0.1, 4.0)
        } else {
            1.0
        };
        info!(
            "starting {:.1}s equal-power crossfade -> {} ({:.1}s)",
            remaining.max(0.5),
            next.video_id,
            next.track.duration_secs
        );
        self.pending_transition = Some(PendingTransition::new(pw, &old_track, &next));
        self.install_cancel(next.cancel);
        self.active = Some(next.track);
        self.active_crossfade = Some(ActiveCrossfade {
            outgoing: old_track,
            total_frames: total_frames.max(1),
            mixed_frames: 0,
            out_rel_gain,
        });
    }

    fn decode_and_feed(&mut self) -> bool {
        let mut decoded_any = false;
        let mut decode_err: Option<(TrackErr, f64)> = None;

        let allow_trailing = self.crossfade_secs == 0;
        if let (Some(track), Some(pw)) = (&mut self.active, &self.pw_out) {
            while pw.shared.ring.available_write() >= 4096 {
                match track.ensure_pcm(self.trim_silence, allow_trailing) {
                    Ok(true) => {}
                    Ok(false) => {
                        self.active_crossfade = None;
                        break;
                    }
                    Err(err) => {
                        let (pos, _) = pos_dur(
                            pw,
                            track.seek_base_secs,
                            track.duration_secs,
                            track.sample_rate,
                        );
                        decode_err = Some((err, pos));
                        break;
                    }
                }

                if let Some(xf) = self.active_crossfade.as_mut() {
                    if xf.outgoing.ensure_pcm(self.trim_silence, false).is_err() {
                        xf.outgoing.decoder_eof = true;
                    }
                    let ring_frames = pw.shared.ring.available_write() / 2;
                    let in_frames = track.pending().len() / 2;
                    let rem_fade = xf.total_frames.saturating_sub(xf.mixed_frames) as usize;
                    let mut frames = ring_frames.min(in_frames).min(rem_fade);
                    let out_avail = xf.outgoing.pending().len() / 2;
                    if out_avail > 0 {
                        frames = frames.min(out_avail);
                    }
                    if frames == 0 {
                        if rem_fade == 0 {
                            self.active_crossfade = None;
                            trim_heap();
                        }
                        break;
                    }

                    let in_slice = &track.pending()[..frames * 2];
                    let out_slice = if out_avail >= frames {
                        &xf.outgoing.pending()[..frames * 2]
                    } else {
                        &[]
                    };
                    let mixed = mix_crossfade_frames(
                        out_slice,
                        in_slice,
                        &mut self.mix_buf,
                        xf.mixed_frames,
                        xf.total_frames,
                        xf.out_rel_gain,
                    );
                    let pushed = pw.shared.ring.push(&self.mix_buf[..mixed * 2]);
                    track.consume_pending(pushed);
                    if out_avail >= frames {
                        xf.outgoing.consume_pending(pushed);
                    }
                    xf.mixed_frames = xf.mixed_frames.saturating_add((pushed / 2) as u64);
                    decoded_any = true;
                    if xf.mixed_frames >= xf.total_frames {
                        self.active_crossfade = None;
                        trim_heap();
                    }
                    if pushed == 0 {
                        break;
                    }
                } else {
                    let pushed = push_pending_pcm(track, pw);
                    decoded_any = true;
                    if pushed == 0 {
                        break;
                    }
                }
            }
        }

        if let Some((err, pos)) = decode_err {
            self.abort_track_on_err(err, pos);
        }
        decoded_any
    }

    fn run(&mut self) {
        'outer: loop {
            self.prefetch.drain(&self.prefetch_rx);

            let mut first = if self.active.is_none() || self.paused {
                self.release_idle_pipewire();
                let wait = if self.pw_out.is_some() {
                    Duration::from_millis(250)
                } else {
                    Duration::from_millis(500)
                };
                match self.cmd_rx.recv_timeout(wait) {
                    Ok(c) => Some(c),
                    Err(std_mpsc::RecvTimeoutError::Timeout) => None,
                    Err(std_mpsc::RecvTimeoutError::Disconnected) => break 'outer,
                }
            } else {
                None
            };
            while let Some(cmd) = first.take().or_else(|| self.cmd_rx.try_recv().ok()) {
                if !self.handle_cmd(cmd) {
                    break 'outer;
                }
            }

            if self.active.is_none() || self.pw_out.is_none() || self.paused {
                continue;
            }

            self.maybe_start_crossfade();
            let decoded_any = self.decode_and_feed();

            // Check if a pending same-rate gapless boundary has been crossed in PipeWire.
            if let (Some(tr), Some(pw)) = (&self.pending_transition, &self.pw_out) {
                let played = pw.shared.played_frames.load(Ordering::Relaxed);
                if played >= tr.boundary_frames {
                    let tr = self.pending_transition.take().unwrap();
                    let overshoot = played.saturating_sub(tr.boundary_frames);
                    pw.shared.played_frames.store(overshoot, Ordering::Relaxed);
                    self.dsp_cfg.track_loudness_db = tr.new_loudness_db;
                    pw.update_dsp(self.dsp_cfg.build(pw.sample_rate));
                    info!(
                        "gapless transition -> {} ({:.1}s)",
                        tr.new_video_id, tr.new_duration
                    );
                    let _ = self.evt_tx.send(PlayerEvent::GaplessTransition {
                        video_id: tr.new_video_id,
                        duration: tr.new_duration,
                    });
                    self.emit_state(false);
                }
            }

            // Handle decoder EOF: gapless handoff if prefetched, otherwise emit Ended on drain.
            let at_eof = self
                .active
                .as_ref()
                .is_some_and(|t| t.decoder_eof && t.pending().is_empty());
            if at_eof && self.pending_transition.is_none() {
                if let (Some(pw), Some(next_sr)) = (
                    &self.pw_out,
                    self.prefetch.ready.as_ref().map(|p| p.track.sample_rate),
                ) {
                    if next_sr == pw.sample_rate {
                        let next = self.prefetch.take_ready().unwrap();
                        let old = self.active.as_ref().unwrap();
                        self.pending_transition = Some(PendingTransition::new(pw, old, &next));
                        self.install_cancel(next.cancel);
                        self.active = Some(next.track);
                        continue 'outer;
                    } else if pw.shared.ring.available_read() == 0 {
                        let next = self.prefetch.take_ready().unwrap();
                        let (sr, new_dur, new_vid) = (
                            next.track.sample_rate,
                            next.track.duration_secs,
                            next.video_id,
                        );
                        self.dsp_cfg.track_loudness_db = next.loudness_db;
                        self.install_cancel(next.cancel);
                        if self.activate_track(next.track, None) {
                            info!("gapless transition (rate switch {sr} Hz) -> {new_vid}");
                            let _ = self.evt_tx.send(PlayerEvent::GaplessTransition {
                                video_id: new_vid,
                                duration: new_dur,
                            });
                            self.emit_state(false);
                            continue 'outer;
                        }
                    }
                } else if let (Some(track), Some(pw)) = (&mut self.active, &self.pw_out)
                    && !track.ended_emitted
                    && pw.shared.ring.available_read() == 0
                {
                    track.ended_emitted = true;
                    pw.set_active(false);
                    let _ = self.evt_tx.send(PlayerEvent::Ended);
                    self.paused = true;
                    self.paused_since = Some(Instant::now());
                }
            }

            if self.last_state_emit.elapsed() >= Duration::from_millis(250)
                && self.applied_seek_epoch == self.seek_epoch.load(Ordering::Acquire)
            {
                self.emit_state(false);
            }

            if let Some(pw) = &self.pw_out
                && (!decoded_any || pw.shared.ring.available_write() < 4096)
            {
                thread::sleep(Duration::from_millis(12));
            }
        }

        self.pw_out = None;
        info!("native Rust audio player shut down");
    }
}
