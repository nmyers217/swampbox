mod decoder;
mod dsp;
mod http_source;
mod pipewire;
mod ring;
pub mod visualizer;

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, mpsc as std_mpsc};
use std::thread;
use std::time::{Duration, Instant};

use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::EqConfig;
use tokio::runtime::Handle as TokioHandle;
use tokio::sync::mpsc;
use tracing::{debug, info, warn};

use self::decoder::ActiveTrack;
use self::dsp::{DspParams, loudness_norm_gain, mix_crossfade_frames};
use self::http_source::{CancelToken, TrackErr};
use self::pipewire::PipeWireOut;
pub use self::visualizer::{VisualizerAnalyzer, VisualizerFrame, VisualizerTap};

#[cfg(target_env = "gnu")]
#[allow(unsafe_code)]
unsafe extern "C" {
    fn malloc_trim(pad: usize) -> std::ffi::c_int;
}

#[inline]
#[allow(unsafe_code)]
fn trim_heap() {
    #[cfg(target_env = "gnu")]
    unsafe {
        let _ = malloc_trim(0);
    }
}

// ---------------------------------------------------------------------------
// Public Command / Event API
// ---------------------------------------------------------------------------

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
    pub fn spawn() -> Result<(Self, mpsc::UnboundedReceiver<PlayerEvent>)> {
        let rt_handle = TokioHandle::current();
        let (cmd_tx, cmd_rx) = std_mpsc::channel::<PlayerCmd>();
        let (evt_tx, evt_rx) = mpsc::unbounded_channel::<PlayerEvent>();
        let active_cancel = Arc::new(Mutex::new(CancelToken::new()));
        let active_cancel_clone = Arc::clone(&active_cancel);
        let load_gen = Arc::new(AtomicU64::new(0));
        let load_gen_clone = Arc::clone(&load_gen);
        let seek_epoch = Arc::new(AtomicU64::new(0));
        let seek_epoch_clone = Arc::clone(&seek_epoch);
        let viz_tap = Arc::new(VisualizerTap::new());
        let viz_tap_clone = Arc::clone(&viz_tap);

        thread::Builder::new()
            .name("swampbox-audio".to_string())
            .spawn(move || {
                run_player_thread(
                    &cmd_rx,
                    &evt_tx,
                    &rt_handle,
                    &active_cancel_clone,
                    &load_gen_clone,
                    &seek_epoch_clone,
                    &viz_tap_clone,
                );
            })
            .map_err(|e| {
                SwampboxError::new(ErrorCode::AudioFailed, format!("audio thread: {e}"))
            })?;

        info!("native Rust audio player spawned (symphonia + libopus + PipeWire)");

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

// ---------------------------------------------------------------------------
// Playback Thread
// ---------------------------------------------------------------------------

struct PrefetchedTrack {
    generation: u64,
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

struct ActiveCrossfade {
    outgoing: ActiveTrack,
    total_frames: u64,
    mixed_frames: u64,
    out_rel_gain: f32,
}

fn track_pos_dur(t: &ActiveTrack, pw: &PipeWireOut) -> (f64, f64) {
    let played = pw.shared.played_frames.load(Ordering::Relaxed) as f64 / f64::from(t.sample_rate);
    let p = t.seek_base_secs + played;
    let clamped = if t.duration_secs > 0.0 {
        p.min(t.duration_secs)
    } else {
        p
    };
    (clamped, t.duration_secs)
}

fn current_pos_dur(
    active: Option<&ActiveTrack>,
    pw_out: Option<&PipeWireOut>,
    pending_transition: Option<&PendingTransition>,
) -> (f64, f64) {
    if let (Some(tr), Some(pw)) = (pending_transition, pw_out) {
        let played =
            pw.shared.played_frames.load(Ordering::Relaxed) as f64 / f64::from(tr.old_sample_rate);
        let p = tr.old_seek_base + played;
        let clamped = if tr.old_duration > 0.0 {
            p.min(tr.old_duration)
        } else {
            p
        };
        return (clamped, tr.old_duration);
    }
    match (active, pw_out) {
        (Some(t), Some(pw)) => track_pos_dur(t, pw),
        (Some(t), None) => (t.seek_base_secs, t.duration_secs),
        (None, _) => (0.0, 0.0),
    }
}

fn install_active_cancel(slot: &Arc<Mutex<CancelToken>>, tok: &CancelToken) {
    if let Ok(mut guard) = slot.lock() {
        *guard = tok.clone();
    }
}

fn run_player_thread(
    cmd_rx: &std_mpsc::Receiver<PlayerCmd>,
    evt_tx: &mpsc::UnboundedSender<PlayerEvent>,
    rt_handle: &TokioHandle,
    active_cancel: &Arc<Mutex<CancelToken>>,
    load_gen: &Arc<AtomicU64>,
    seek_epoch: &Arc<AtomicU64>,
    viz_tap: &Arc<VisualizerTap>,
) {
    let client = reqwest::Client::builder()
        .connect_timeout(Duration::from_secs(10))
        .timeout(Duration::from_secs(20))
        .pool_max_idle_per_host(2)
        .pool_idle_timeout(Duration::from_secs(30))
        .tcp_keepalive(Duration::from_secs(15))
        .build()
        .unwrap_or_else(|_| reqwest::Client::new());

    let mut pw_out: Option<PipeWireOut> = None;
    let mut active: Option<ActiveTrack> = None;
    let mut cur_cancel = CancelToken::new();
    let mut paused = true;
    let mut volume: u8 = 80;
    let mut muted = false;
    let mut eq = EqConfig::default();
    let mut normalize_loudness = true;
    let mut crossfade_secs: u8 = 0;
    let mut trim_silence = false;
    let mut track_loudness_db: Option<f64> = None;
    let mut active_crossfade: Option<ActiveCrossfade> = None;
    let mut mix_buf: Vec<f32> = Vec::new();
    let mut last_state_emit = Instant::now();
    let mut applied_seek_epoch: u64 = 0;

    // Background next-track prefetch & gapless transition state
    let (prefetch_tx, prefetch_rx) = std_mpsc::channel::<PrefetchedTrack>();
    let mut prefetch_gen: u64 = 0;
    let mut prefetch_cancel: Option<CancelToken> = None;
    let mut prefetch_in_flight_vid: Option<String> = None;
    let mut prefetched: Option<PrefetchedTrack> = None;
    let mut pending_transition: Option<PendingTransition> = None;

    let emit_state = |evt_tx: &mpsc::UnboundedSender<PlayerEvent>,
                      active: &Option<ActiveTrack>,
                      pw_out: &Option<PipeWireOut>,
                      pending_transition: &Option<PendingTransition>,
                      paused: bool,
                      buffering: bool| {
        let (pos, dur) = current_pos_dur(
            active.as_ref(),
            pw_out.as_ref(),
            pending_transition.as_ref(),
        );
        let _ = evt_tx.send(PlayerEvent::State {
            playing: active.is_some() && !paused && !buffering,
            buffering,
            position: pos,
            duration: dur,
        });
    };

    'outer: loop {
        // 0. Collect any completed background prefetch
        while let Ok(item) = prefetch_rx.try_recv() {
            if item.generation == prefetch_gen && !item.cancel.is_cancelled() {
                debug!(
                    "prefetched next track ready: {} ({} Hz, {:.1}s)",
                    item.video_id, item.track.sample_rate, item.track.duration_secs
                );
                prefetch_in_flight_vid = None;
                prefetched = Some(item);
            }
        }

        // 1. Drain commands (blocking with short timeout when idle or paused)
        let mut pending_cmds = Vec::new();
        if active.is_none() || paused {
            match cmd_rx.recv_timeout(Duration::from_millis(120)) {
                Ok(c) => pending_cmds.push(c),
                Err(std_mpsc::RecvTimeoutError::Timeout) => {}
                Err(std_mpsc::RecvTimeoutError::Disconnected) => break 'outer,
            }
        }
        while let Ok(c) = cmd_rx.try_recv() {
            pending_cmds.push(c);
        }

        for cmd in pending_cmds {
            match cmd {
                PlayerCmd::PrefetchNext {
                    video_id,
                    url,
                    user_agent,
                    loudness_db,
                } => {
                    if prefetched.as_ref().is_some_and(|p| p.video_id == video_id)
                        || prefetch_in_flight_vid.as_deref() == Some(video_id.as_str())
                    {
                        continue;
                    }
                    if let Some(tok) = prefetch_cancel.take() {
                        tok.cancel();
                    }
                    prefetched = None;
                    prefetch_gen = prefetch_gen.wrapping_add(1);
                    let my_gen = prefetch_gen;
                    let tok = CancelToken::new();
                    prefetch_cancel = Some(tok.clone());
                    prefetch_in_flight_vid = Some(video_id.clone());

                    let client_bg = client.clone();
                    let rt_bg = rt_handle.clone();
                    let tx_bg = prefetch_tx.clone();
                    rt_handle.spawn_blocking(move || {
                        match ActiveTrack::open(
                            &client_bg,
                            &rt_bg,
                            url,
                            user_agent,
                            Arc::clone(&tok.flag),
                            Arc::clone(&tok.notify),
                            0.0,
                        ) {
                            Ok(track) => {
                                if !tok.is_cancelled() {
                                    let _ = tx_bg.send(PrefetchedTrack {
                                        generation: my_gen,
                                        video_id,
                                        track,
                                        loudness_db,
                                        cancel: tok,
                                    });
                                }
                            }
                            Err(err) => {
                                if !tok.is_cancelled() {
                                    debug!("next-track prefetch failed for {video_id}: {err:?}");
                                }
                            }
                        }
                    });
                }
                PlayerCmd::ClearPrefetch => {
                    if let Some(tok) = prefetch_cancel.take() {
                        tok.cancel();
                    }
                    prefetch_gen = prefetch_gen.wrapping_add(1);
                    prefetch_in_flight_vid = None;
                    prefetched = None;
                }
                PlayerCmd::LoadUrl {
                    video_id,
                    url,
                    user_agent,
                    start_paused,
                    seek_secs,
                    loudness_db,
                } => {
                    // Drain any prefetch that just completed before deciding whether to reuse it.
                    while let Ok(item) = prefetch_rx.try_recv() {
                        if item.generation == prefetch_gen && !item.cancel.is_cancelled() {
                            prefetched = Some(item);
                        }
                    }

                    let my_load_gen = load_gen.load(Ordering::Acquire);
                    applied_seek_epoch = seek_epoch.load(Ordering::Acquire);
                    pending_transition = None;
                    active_crossfade = None;
                    if let Some(pw) = &pw_out {
                        pw.clear_ring();
                    }
                    active = None;
                    paused = start_paused;
                    track_loudness_db = loudness_db;

                    // Instant skip: reuse the already-buffered prefetched track if it matches!
                    let reused_pref = if seek_secs <= 0.25
                        && prefetched.as_ref().is_some_and(|p| p.video_id == video_id)
                    {
                        prefetched.take()
                    } else {
                        None
                    };

                    if let Some(tok) = prefetch_cancel.take()
                        && reused_pref.is_none()
                    {
                        tok.cancel();
                    }
                    prefetch_gen = prefetch_gen.wrapping_add(1);
                    prefetch_in_flight_vid = None;
                    prefetched = None;

                    let open_result = if let Some(pref) = reused_pref {
                        debug!("instant-skip using prefetched track for {video_id}");
                        cur_cancel = pref.cancel;
                        install_active_cancel(active_cancel, &cur_cancel);
                        if track_loudness_db.is_none() {
                            track_loudness_db = pref.loudness_db;
                        }
                        Ok(pref.track)
                    } else {
                        emit_state(evt_tx, &active, &pw_out, &pending_transition, paused, true);
                        cur_cancel = CancelToken::new();
                        install_active_cancel(active_cancel, &cur_cancel);
                        ActiveTrack::open(
                            &client,
                            rt_handle,
                            url,
                            user_agent,
                            Arc::clone(&cur_cancel.flag),
                            Arc::clone(&cur_cancel.notify),
                            seek_secs,
                        )
                    };

                    if my_load_gen != load_gen.load(Ordering::Acquire) || cur_cancel.is_cancelled()
                    {
                        continue;
                    }

                    match open_result {
                        Ok(mut track) => {
                            let sr = track.sample_rate;
                            let dsp = DspParams::build(
                                &eq,
                                volume,
                                muted,
                                track_loudness_db,
                                normalize_loudness,
                                sr,
                            );

                            let need_reopen = pw_out.as_ref().is_none_or(|pw| pw.sample_rate != sr);
                            if need_reopen {
                                pw_out = None;
                                match PipeWireOut::open(sr, dsp, paused, Arc::clone(viz_tap)) {
                                    Ok(pw) => pw_out = Some(pw),
                                    Err(e) => {
                                        let _ = evt_tx.send(PlayerEvent::Error(e.to_string()));
                                        continue;
                                    }
                                }
                            } else if let Some(pw) = &pw_out {
                                pw.clear_ring();
                                pw.update_dsp(dsp);
                                pw.shared.played_frames.store(0, Ordering::Relaxed);
                            }

                            // Pre-fill a small cushion (~80 ms) before activating PipeWire
                            let mut prefill_err: Option<TrackErr> = None;
                            if let Some(pw) = &pw_out {
                                let target_samples = (sr as usize * 2) / 12;
                                while pw.shared.ring.available_read() < target_samples
                                    && !track.decoder_eof
                                    && !cur_cancel.is_cancelled()
                                {
                                    if track.pending_offset < track.pending_pcm.len() {
                                        let pushed = pw
                                            .shared
                                            .ring
                                            .push(&track.pending_pcm[track.pending_offset..]);
                                        track.pending_offset += pushed;
                                        track.decoded_frames = track
                                            .decoded_frames
                                            .saturating_add((pushed / 2) as u64);
                                        if pushed == 0 {
                                            break;
                                        }
                                    } else {
                                        match track.decode_next_packet() {
                                            Ok(true) => {
                                                track.apply_silence_trim(trim_silence);
                                            }
                                            Ok(false) => break,
                                            Err(e) => {
                                                prefill_err = Some(e);
                                                break;
                                            }
                                        }
                                    }
                                }
                                if prefill_err.is_none() {
                                    pw.shared.played_frames.store(0, Ordering::Relaxed);
                                    pw.set_active(!paused);
                                }
                            }

                            if let Some(err) = prefill_err {
                                if let Some(pw) = &pw_out {
                                    pw.clear_ring();
                                }
                                paused = true;
                                if !cur_cancel.is_cancelled() {
                                    match err {
                                        TrackErr::Expired(reason) => {
                                            let _ = evt_tx.send(PlayerEvent::StreamExpired {
                                                position: seek_secs.max(0.0),
                                                reason,
                                            });
                                        }
                                        TrackErr::Failed(e) => {
                                            let _ = evt_tx.send(PlayerEvent::Error(e.to_string()));
                                        }
                                    }
                                }
                                continue;
                            }

                            active = Some(track);
                            trim_heap();
                            emit_state(
                                evt_tx,
                                &active,
                                &pw_out,
                                &pending_transition,
                                paused,
                                false,
                            );
                            last_state_emit = Instant::now();
                        }
                        Err(err) => {
                            if !cur_cancel.is_cancelled() {
                                match err {
                                    TrackErr::Expired(reason) => {
                                        let _ = evt_tx.send(PlayerEvent::StreamExpired {
                                            position: seek_secs.max(0.0),
                                            reason,
                                        });
                                    }
                                    TrackErr::Failed(e) => {
                                        let _ = evt_tx.send(PlayerEvent::Error(e.to_string()));
                                    }
                                }
                            }
                        }
                    }
                }
                PlayerCmd::SetPaused(p) => {
                    paused = p;
                    if let Some(pw) = &pw_out {
                        pw.set_active(!paused && active.is_some());
                    }
                    emit_state(evt_tx, &active, &pw_out, &pending_transition, paused, false);
                    last_state_emit = Instant::now();
                }
                PlayerCmd::Seek(secs) => {
                    applied_seek_epoch = seek_epoch.load(Ordering::Acquire);
                    pending_transition = None;
                    active_crossfade = None;
                    if let (Some(track), Some(pw)) = (&mut active, &pw_out) {
                        pw.clear_ring();
                        match track.seek(secs) {
                            Ok(_) => {
                                pw.shared.played_frames.store(0, Ordering::Relaxed);
                                pw.set_active(!paused);
                                emit_state(
                                    evt_tx,
                                    &active,
                                    &pw_out,
                                    &pending_transition,
                                    paused,
                                    false,
                                );
                                last_state_emit = Instant::now();
                            }
                            Err(TrackErr::Expired(reason)) => {
                                pw.clear_ring();
                                active = None;
                                paused = true;
                                if !cur_cancel.is_cancelled() {
                                    let _ = evt_tx.send(PlayerEvent::StreamExpired {
                                        position: secs.max(0.0),
                                        reason,
                                    });
                                }
                            }
                            Err(TrackErr::Failed(e)) => {
                                warn!("audio seek failed: {e}");
                                pw.set_active(!paused);
                            }
                        }
                    }
                }
                PlayerCmd::SetVolume(v) => {
                    volume = v.min(100);
                    if let Some(pw) = &pw_out {
                        pw.update_dsp(DspParams::build(
                            &eq,
                            volume,
                            muted,
                            track_loudness_db,
                            normalize_loudness,
                            pw.sample_rate,
                        ));
                    }
                }
                PlayerCmd::SetMuted(m) => {
                    muted = m;
                    if let Some(pw) = &pw_out {
                        pw.update_dsp(DspParams::build(
                            &eq,
                            volume,
                            muted,
                            track_loudness_db,
                            normalize_loudness,
                            pw.sample_rate,
                        ));
                    }
                }
                PlayerCmd::SetEq(new_eq) => {
                    eq = new_eq;
                    if let Some(pw) = &pw_out {
                        pw.update_dsp(DspParams::build(
                            &eq,
                            volume,
                            muted,
                            track_loudness_db,
                            normalize_loudness,
                            pw.sample_rate,
                        ));
                    }
                }
                PlayerCmd::SetNormalizeLoudness(enabled) => {
                    normalize_loudness = enabled;
                    if let Some(pw) = &pw_out {
                        pw.update_dsp(DspParams::build(
                            &eq,
                            volume,
                            muted,
                            track_loudness_db,
                            normalize_loudness,
                            pw.sample_rate,
                        ));
                    }
                }
                PlayerCmd::SetCrossfade(secs) => {
                    crossfade_secs = secs.min(12);
                }
                PlayerCmd::SetTrimSilence(enabled) => {
                    trim_silence = enabled;
                }
                PlayerCmd::Stop => {
                    if let Some(tok) = prefetch_cancel.take() {
                        tok.cancel();
                    }
                    prefetch_gen = prefetch_gen.wrapping_add(1);
                    prefetch_in_flight_vid = None;
                    prefetched = None;
                    pending_transition = None;
                    active_crossfade = None;
                    if let Some(pw) = &pw_out {
                        pw.clear_ring();
                        pw.shared.played_frames.store(0, Ordering::Relaxed);
                    }
                    active = None;
                    paused = true;
                    track_loudness_db = None;
                    trim_heap();
                    emit_state(evt_tx, &active, &pw_out, &pending_transition, paused, false);
                }
                PlayerCmd::Shutdown => {
                    if let Some(tok) = prefetch_cancel.take() {
                        tok.cancel();
                    }
                    break 'outer;
                }
            }
        }

        // 2. Decode & feed ring buffer while active and playing
        if active.is_some() && pw_out.is_some() && !paused {
            let mut decoded_any = false;

            // 2-pre. Trigger equal-power crossfade into prefetched same-rate track when entering
            // the configured overlap window at the end of the active track.
            if crossfade_secs > 0
                && active_crossfade.is_none()
                && pending_transition.is_none()
                && let (Some(track), Some(pw)) = (&active, &pw_out)
                && !track.decoder_eof
                && track.duration_secs > 4.0
                && prefetched
                    .as_ref()
                    .is_some_and(|p| p.track.sample_rate == pw.sample_rate)
            {
                let effective_fade = f64::from(crossfade_secs).min(track.duration_secs * 0.35);
                let remaining = (track.duration_secs - track.decoded_position_secs()).max(0.0);
                if remaining <= effective_fade {
                    let next = prefetched.take().unwrap();
                    prefetch_cancel = None;
                    let old_track = active.take().unwrap();
                    let buffered_frames = (pw.shared.ring.available_read() / 2) as u64;
                    let boundary_frames = pw
                        .shared
                        .played_frames
                        .load(Ordering::Relaxed)
                        .saturating_add(buffered_frames);
                    let total_frames =
                        (remaining.max(0.5) * f64::from(pw.sample_rate)).round() as u64;
                    let out_norm = loudness_norm_gain(track_loudness_db, normalize_loudness);
                    let in_norm = loudness_norm_gain(next.loudness_db, normalize_loudness);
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
                    pending_transition = Some(PendingTransition {
                        boundary_frames,
                        old_duration: old_track.duration_secs,
                        old_seek_base: old_track.seek_base_secs,
                        old_sample_rate: old_track.sample_rate,
                        new_video_id: next.video_id,
                        new_loudness_db: next.loudness_db,
                        new_duration: next.track.duration_secs,
                    });
                    cur_cancel = next.cancel;
                    install_active_cancel(active_cancel, &cur_cancel);
                    active = Some(next.track);
                    active_crossfade = Some(ActiveCrossfade {
                        outgoing: old_track,
                        total_frames: total_frames.max(1),
                        mixed_frames: 0,
                        out_rel_gain,
                    });
                }
            }

            if let (Some(track), Some(pw)) = (&mut active, &pw_out) {
                while pw.shared.ring.available_write() >= 4096 {
                    if let Some(xf) = active_crossfade.as_mut() {
                        // Ensure incoming track has decoded PCM (with optional leading silence trim).
                        if track.pending_offset >= track.pending_pcm.len() {
                            if track.decoder_eof {
                                active_crossfade = None;
                                break;
                            }
                            match track.decode_next_packet() {
                                Ok(true) => {
                                    track.apply_silence_trim(trim_silence);
                                    decoded_any = true;
                                    continue;
                                }
                                Ok(false) => {
                                    active_crossfade = None;
                                    break;
                                }
                                Err(err) => {
                                    let (pos, _) = track_pos_dur(track, pw);
                                    if !cur_cancel.is_cancelled() {
                                        match err {
                                            TrackErr::Expired(reason) => {
                                                let _ = evt_tx.send(PlayerEvent::StreamExpired {
                                                    position: pos,
                                                    reason,
                                                });
                                            }
                                            TrackErr::Failed(e) => {
                                                let _ =
                                                    evt_tx.send(PlayerEvent::Error(e.to_string()));
                                            }
                                        }
                                    }
                                    pw.clear_ring();
                                    active = None;
                                    active_crossfade = None;
                                    pending_transition = None;
                                    paused = true;
                                    break;
                                }
                            }
                        }

                        // Ensure outgoing track has PCM if it hasn't hit EOF yet.
                        if xf.outgoing.pending_offset >= xf.outgoing.pending_pcm.len()
                            && !xf.outgoing.decoder_eof
                        {
                            match xf.outgoing.decode_next_packet() {
                                Ok(true) => {
                                    xf.outgoing.apply_silence_trim(trim_silence);
                                    if xf.outgoing.pending_offset >= xf.outgoing.pending_pcm.len() {
                                        continue;
                                    }
                                }
                                Ok(false) | Err(_) => {
                                    xf.outgoing.decoder_eof = true;
                                }
                            }
                        }

                        let ring_frames = pw.shared.ring.available_write() / 2;
                        let in_frames = (track.pending_pcm.len() - track.pending_offset) / 2;
                        let rem_fade = xf.total_frames.saturating_sub(xf.mixed_frames) as usize;
                        let mut frames = ring_frames.min(in_frames).min(rem_fade);
                        let out_avail =
                            (xf.outgoing.pending_pcm.len() - xf.outgoing.pending_offset) / 2;
                        if out_avail > 0 {
                            frames = frames.min(out_avail);
                        }
                        if frames == 0 {
                            if rem_fade == 0 {
                                active_crossfade = None;
                                trim_heap();
                            }
                            break;
                        }

                        let in_slice = &track.pending_pcm
                            [track.pending_offset..track.pending_offset + frames * 2];
                        let out_slice = if out_avail >= frames {
                            &xf.outgoing.pending_pcm[xf.outgoing.pending_offset
                                ..xf.outgoing.pending_offset + frames * 2]
                        } else {
                            &[]
                        };

                        let mixed = mix_crossfade_frames(
                            out_slice,
                            in_slice,
                            &mut mix_buf,
                            xf.mixed_frames,
                            xf.total_frames,
                            xf.out_rel_gain,
                        );
                        let pushed = pw.shared.ring.push(&mix_buf[..mixed * 2]);
                        let pushed_frames = pushed / 2;
                        track.pending_offset += pushed;
                        track.decoded_frames =
                            track.decoded_frames.saturating_add(pushed_frames as u64);
                        if out_avail >= frames {
                            xf.outgoing.pending_offset += pushed;
                            xf.outgoing.decoded_frames = xf
                                .outgoing
                                .decoded_frames
                                .saturating_add(pushed_frames as u64);
                        }
                        xf.mixed_frames = xf.mixed_frames.saturating_add(pushed_frames as u64);
                        decoded_any = true;

                        if xf.mixed_frames >= xf.total_frames {
                            active_crossfade = None;
                            trim_heap();
                        }
                        if pushed == 0 {
                            break;
                        }
                        continue;
                    }

                    if track.pending_offset < track.pending_pcm.len() {
                        let pushed = pw
                            .shared
                            .ring
                            .push(&track.pending_pcm[track.pending_offset..]);
                        track.pending_offset += pushed;
                        track.decoded_frames =
                            track.decoded_frames.saturating_add((pushed / 2) as u64);
                        decoded_any = true;
                        if pushed == 0 {
                            break;
                        }
                        continue;
                    }

                    if track.decoder_eof {
                        break;
                    }

                    match track.decode_next_packet() {
                        Ok(true) => {
                            track.apply_silence_trim(trim_silence);
                            decoded_any = true;
                        }
                        Ok(false) => {
                            break;
                        }
                        Err(err) => {
                            let (pos, _) = track_pos_dur(track, pw);
                            if !cur_cancel.is_cancelled() {
                                match err {
                                    TrackErr::Expired(reason) => {
                                        let _ = evt_tx.send(PlayerEvent::StreamExpired {
                                            position: pos,
                                            reason,
                                        });
                                    }
                                    TrackErr::Failed(e) => {
                                        let _ = evt_tx.send(PlayerEvent::Error(e.to_string()));
                                    }
                                }
                            }
                            pw.clear_ring();
                            active = None;
                            active_crossfade = None;
                            pending_transition = None;
                            paused = true;
                            break;
                        }
                    }
                }
            }

            // 2a. Check if a pending same-rate gapless boundary has been crossed in PipeWire.
            if let (Some(tr), Some(pw)) = (&pending_transition, &pw_out) {
                let played = pw.shared.played_frames.load(Ordering::Relaxed);
                if played >= tr.boundary_frames {
                    let tr = pending_transition.take().unwrap();
                    let overshoot = played.saturating_sub(tr.boundary_frames);
                    pw.shared.played_frames.store(overshoot, Ordering::Relaxed);
                    track_loudness_db = tr.new_loudness_db;
                    pw.update_dsp(DspParams::build(
                        &eq,
                        volume,
                        muted,
                        track_loudness_db,
                        normalize_loudness,
                        pw.sample_rate,
                    ));
                    info!(
                        "gapless transition -> {} ({:.1}s)",
                        tr.new_video_id, tr.new_duration
                    );
                    let _ = evt_tx.send(PlayerEvent::GaplessTransition {
                        video_id: tr.new_video_id,
                        duration: tr.new_duration,
                    });
                    emit_state(evt_tx, &active, &pw_out, &pending_transition, paused, false);
                    last_state_emit = Instant::now();
                }
            }

            // 2b. Handle decoder EOF: gapless handoff if prefetched, otherwise emit Ended on drain.
            let at_decoder_eof = active
                .as_ref()
                .is_some_and(|t| t.decoder_eof && t.pending_offset >= t.pending_pcm.len());
            if at_decoder_eof && pending_transition.is_none() {
                if let (Some(pw), Some(next_sr)) =
                    (&pw_out, prefetched.as_ref().map(|p| p.track.sample_rate))
                {
                    if next_sr == pw.sample_rate {
                        // True sample-accurate gapless transition: feed Track B directly into the
                        // active PipeWire ring right behind Track A's remaining buffered frames.
                        let next = prefetched.take().unwrap();
                        prefetch_cancel = None;
                        let old = active.as_ref().unwrap();
                        let buffered_frames = (pw.shared.ring.available_read() / 2) as u64;
                        let boundary_frames = pw
                            .shared
                            .played_frames
                            .load(Ordering::Relaxed)
                            .saturating_add(buffered_frames);
                        pending_transition = Some(PendingTransition {
                            boundary_frames,
                            old_duration: old.duration_secs,
                            old_seek_base: old.seek_base_secs,
                            old_sample_rate: old.sample_rate,
                            new_video_id: next.video_id,
                            new_loudness_db: next.loudness_db,
                            new_duration: next.track.duration_secs,
                        });
                        cur_cancel = next.cancel;
                        install_active_cancel(active_cancel, &cur_cancel);
                        active = Some(next.track);
                        continue 'outer;
                    } else if pw.shared.ring.available_read() == 0 {
                        // Sample rate changed (e.g. 44.1 kHz AAC -> 48 kHz Opus): wait for drain,
                        // then reopen PipeWire immediately with the already-buffered track.
                        let mut next = prefetched.take().unwrap();
                        prefetch_cancel = None;
                        let sr = next.track.sample_rate;
                        let new_dur = next.track.duration_secs;
                        let new_vid = next.video_id;
                        track_loudness_db = next.loudness_db;
                        cur_cancel = next.cancel;
                        install_active_cancel(active_cancel, &cur_cancel);

                        let dsp = DspParams::build(
                            &eq,
                            volume,
                            muted,
                            track_loudness_db,
                            normalize_loudness,
                            sr,
                        );
                        pw_out = None;
                        match PipeWireOut::open(sr, dsp, paused, Arc::clone(viz_tap)) {
                            Ok(new_pw) => {
                                let target_samples = (sr as usize * 2) / 12;
                                while new_pw.shared.ring.available_read() < target_samples
                                    && !next.track.decoder_eof
                                    && !cur_cancel.is_cancelled()
                                {
                                    if next.track.pending_offset < next.track.pending_pcm.len() {
                                        let pushed = new_pw.shared.ring.push(
                                            &next.track.pending_pcm[next.track.pending_offset..],
                                        );
                                        next.track.pending_offset += pushed;
                                        next.track.decoded_frames = next
                                            .track
                                            .decoded_frames
                                            .saturating_add((pushed / 2) as u64);
                                        if pushed == 0 {
                                            break;
                                        }
                                    } else if matches!(next.track.decode_next_packet(), Ok(true)) {
                                        next.track.apply_silence_trim(trim_silence);
                                    } else {
                                        break;
                                    }
                                }
                                new_pw.shared.played_frames.store(0, Ordering::Relaxed);
                                new_pw.set_active(!paused);
                                pw_out = Some(new_pw);
                                active = Some(next.track);
                                info!("gapless transition (rate switch {sr} Hz) -> {new_vid}");
                                let _ = evt_tx.send(PlayerEvent::GaplessTransition {
                                    video_id: new_vid,
                                    duration: new_dur,
                                });
                                emit_state(
                                    evt_tx,
                                    &active,
                                    &pw_out,
                                    &pending_transition,
                                    paused,
                                    false,
                                );
                                last_state_emit = Instant::now();
                                continue 'outer;
                            }
                            Err(e) => {
                                active = None;
                                paused = true;
                                let _ = evt_tx.send(PlayerEvent::Error(e.to_string()));
                            }
                        }
                    }
                } else if let (Some(track), Some(pw)) = (&mut active, &pw_out)
                    && !track.ended_emitted
                    && pw.shared.ring.available_read() == 0
                {
                    track.ended_emitted = true;
                    pw.set_active(false);
                    let _ = evt_tx.send(PlayerEvent::Ended);
                    paused = true;
                }
            }

            if last_state_emit.elapsed() >= Duration::from_millis(250)
                && applied_seek_epoch == seek_epoch.load(Ordering::Acquire)
            {
                emit_state(evt_tx, &active, &pw_out, &pending_transition, paused, false);
                last_state_emit = Instant::now();
            }

            // Pace loop when ring is topped up so CPU stays near 0%
            if let Some(pw) = &pw_out
                && (!decoded_any || pw.shared.ring.available_write() < 4096)
            {
                thread::sleep(Duration::from_millis(12));
            }
        }
    }

    drop(pw_out);
    info!("native Rust audio player shut down");
}
