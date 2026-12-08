#![allow(unsafe_code)]

use std::cell::UnsafeCell;
use std::ffi::{c_float, c_int, c_uchar, c_void};
use std::io::{self, Read, Seek, SeekFrom};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, mpsc as std_mpsc};
use std::thread;
use std::time::{Duration, Instant};

use reqwest::header::{CONTENT_LENGTH, CONTENT_RANGE, RANGE, USER_AGENT};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::EqConfig;
use symphonia::core::audio::SampleBuffer;
use symphonia::core::codecs::{CODEC_TYPE_NULL, CODEC_TYPE_OPUS, Decoder, DecoderOptions};
use symphonia::core::errors::Error as SymphError;
use symphonia::core::formats::{FormatOptions, FormatReader, SeekMode, SeekTo};
use symphonia::core::io::{MediaSource, MediaSourceStream, MediaSourceStreamOptions};
use symphonia::core::meta::MetadataOptions;
use symphonia::core::probe::Hint;
use symphonia::core::units::Time;
use tokio::runtime::Handle as TokioHandle;
use tokio::sync::{Notify, mpsc};
use tracing::{debug, info, warn};

const EQ_FREQS: [f64; 10] = [
    32.0, 64.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0,
];

/// Power-of-two ring capacity in f32 samples (32,768 stereo frames ≈ 682 ms @ 48 kHz = 256 KB).
const RING_CAP: usize = 65_536;
const RING_MASK: usize = RING_CAP - 1;

/// HTTP range chunk size (256 KB keeps memory flat and streams smoothly from googlevideo).
const HTTP_CHUNK_BYTES: u64 = 256 * 1024;

/// Maximum Opus frame size (120 ms @ 48 kHz).
const OPUS_MAX_FRAME_SAMPLES: usize = 5760;

// ---------------------------------------------------------------------------
// PipeWire C shim FFI (compiled from src/pw_shim.c)
// ---------------------------------------------------------------------------

#[repr(C)]
struct SwampboxPw {
    _private: [u8; 0],
}

type FillCb = unsafe extern "C" fn(userdata: *mut c_void, out: *mut c_float, frames: u32);

unsafe extern "C" {
    fn swampbox_pw_open(
        sample_rate: u32,
        channels: u32,
        fill_cb: FillCb,
        userdata: *mut c_void,
    ) -> *mut SwampboxPw;
    fn swampbox_pw_set_active(pw: *mut SwampboxPw, active: c_int);
    fn swampbox_pw_close(pw: *mut SwampboxPw);
}

// ---------------------------------------------------------------------------
// libopus FFI (only 3 functions, opaque pointer)
// ---------------------------------------------------------------------------

#[repr(C)]
struct OpusDecoderRaw {
    _private: [u8; 0],
}

unsafe extern "C" {
    fn opus_decoder_create(fs: c_int, channels: c_int, error: *mut c_int) -> *mut OpusDecoderRaw;
    fn opus_decode_float(
        st: *mut OpusDecoderRaw,
        data: *const c_uchar,
        len: c_int,
        pcm: *mut c_float,
        frame_size: c_int,
        decode_fec: c_int,
    ) -> c_int;
    fn opus_decoder_destroy(st: *mut OpusDecoderRaw);
}

struct OpusDec {
    raw: *mut OpusDecoderRaw,
    pcm: Vec<f32>,
}

// SAFETY: `OpusDecoder` holds no thread-local state and is only ever accessed by its single owner.
unsafe impl Send for OpusDec {}

impl OpusDec {
    fn new() -> Result<Self> {
        let mut err: c_int = 0;
        let raw = unsafe { opus_decoder_create(48_000, 2, &raw mut err) };
        if raw.is_null() || err != 0 {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("opus_decoder_create failed: {err}"),
            ));
        }
        Ok(Self {
            raw,
            pcm: vec![0.0f32; OPUS_MAX_FRAME_SAMPLES * 2],
        })
    }

    fn decode(&mut self, packet: &[u8]) -> Result<&[f32]> {
        let Ok(pkt_len) = c_int::try_from(packet.len()) else {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                "opus packet too large",
            ));
        };
        let frames = unsafe {
            opus_decode_float(
                self.raw,
                packet.as_ptr(),
                pkt_len,
                self.pcm.as_mut_ptr(),
                c_int::try_from(OPUS_MAX_FRAME_SAMPLES).unwrap_or(5760),
                0,
            )
        };
        if frames < 0 {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("opus_decode_float error: {frames}"),
            ));
        }
        Ok(&self.pcm[..frames as usize * 2])
    }
}

impl Drop for OpusDec {
    fn drop(&mut self) {
        if !self.raw.is_null() {
            unsafe { opus_decoder_destroy(self.raw) };
        }
    }
}

#[cfg(target_env = "gnu")]
unsafe extern "C" {
    fn malloc_trim(pad: usize) -> c_int;
}

#[inline]
fn trim_heap() {
    #[cfg(target_env = "gnu")]
    unsafe {
        let _ = malloc_trim(0);
    }
}

// ---------------------------------------------------------------------------
// Public Command / Event API (drop-in replacement for MpvPlayer)
// ---------------------------------------------------------------------------

#[derive(Debug, Clone)]
struct CancelToken {
    flag: Arc<AtomicBool>,
    notify: Arc<Notify>,
}

impl CancelToken {
    fn new() -> Self {
        Self {
            flag: Arc::new(AtomicBool::new(false)),
            notify: Arc::new(Notify::new()),
        }
    }

    fn cancel(&self) {
        self.flag.store(true, Ordering::Release);
        self.notify.notify_waiters();
    }

    fn is_cancelled(&self) -> bool {
        self.flag.load(Ordering::Acquire)
    }
}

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
            },
            evt_rx,
        ))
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
// Lock-free SPSC Ring Buffer
// ---------------------------------------------------------------------------

struct SpscRing {
    buf: Box<[UnsafeCell<f32>; RING_CAP]>,
    read_pos: AtomicUsize,
    write_pos: AtomicUsize,
}

unsafe impl Sync for SpscRing {}
unsafe impl Send for SpscRing {}

impl SpscRing {
    fn new() -> Self {
        let vec: Vec<UnsafeCell<f32>> = (0..RING_CAP).map(|_| UnsafeCell::new(0.0)).collect();
        let boxed: Box<[UnsafeCell<f32>; RING_CAP]> = vec
            .into_boxed_slice()
            .try_into()
            .unwrap_or_else(|_| unreachable!());
        Self {
            buf: boxed,
            read_pos: AtomicUsize::new(0),
            write_pos: AtomicUsize::new(0),
        }
    }

    #[inline]
    fn available_read(&self) -> usize {
        let w = self.write_pos.load(Ordering::Acquire);
        let r = self.read_pos.load(Ordering::Relaxed);
        w.wrapping_sub(r)
    }

    #[inline]
    fn available_write(&self) -> usize {
        RING_CAP.saturating_sub(self.available_read())
    }

    fn push(&self, samples: &[f32]) -> usize {
        let avail = self.available_write();
        let n = samples.len().min(avail);
        if n == 0 {
            return 0;
        }
        let w = self.write_pos.load(Ordering::Relaxed);
        for (i, &s) in samples[..n].iter().enumerate() {
            let idx = w.wrapping_add(i) & RING_MASK;
            unsafe {
                *self.buf[idx].get() = s;
            }
        }
        self.write_pos.store(w.wrapping_add(n), Ordering::Release);
        n
    }

    fn pop(&self, dst: &mut [f32]) -> usize {
        let avail = self.available_read();
        let n = dst.len().min(avail);
        if n == 0 {
            return 0;
        }
        let r = self.read_pos.load(Ordering::Relaxed);
        for (i, slot) in dst[..n].iter_mut().enumerate() {
            let idx = r.wrapping_add(i) & RING_MASK;
            *slot = unsafe { *self.buf[idx].get() };
        }
        self.read_pos.store(r.wrapping_add(n), Ordering::Release);
        n
    }

    /// Only call when PipeWire stream is inactive / stopped.
    fn clear_when_stopped(&self) {
        let w = self.write_pos.load(Ordering::Relaxed);
        self.read_pos.store(w, Ordering::Release);
    }
}

// ---------------------------------------------------------------------------
// Pure-Rust 10-Band Biquad EQ + Loudness + Volume DSP
// ---------------------------------------------------------------------------

#[derive(Debug, Clone, Copy)]
struct BiquadCoeffs {
    b0: f32,
    b1: f32,
    b2: f32,
    a1: f32,
    a2: f32,
}

impl Default for BiquadCoeffs {
    fn default() -> Self {
        Self {
            b0: 1.0,
            b1: 0.0,
            b2: 0.0,
            a1: 0.0,
            a2: 0.0,
        }
    }
}

impl BiquadCoeffs {
    fn lowshelf(freq: f64, sample_rate: f64, gain_db: f64) -> Self {
        let a = 10.0_f64.powf(gain_db / 40.0);
        let w0 = 2.0 * std::f64::consts::PI * freq / sample_rate;
        let cos_w0 = w0.cos();
        let sin_w0 = w0.sin();
        let alpha = sin_w0 / 2.0 * 2.0_f64.sqrt(); // S = 1.0
        let two_sqrt_a_alpha = 2.0 * a.sqrt() * alpha;

        let b0 = a * ((a + 1.0) - (a - 1.0) * cos_w0 + two_sqrt_a_alpha);
        let b1 = 2.0 * a * ((a - 1.0) - (a + 1.0) * cos_w0);
        let b2 = a * ((a + 1.0) - (a - 1.0) * cos_w0 - two_sqrt_a_alpha);
        let a0 = (a + 1.0) + (a - 1.0) * cos_w0 + two_sqrt_a_alpha;
        let a1 = -2.0 * ((a - 1.0) + (a + 1.0) * cos_w0);
        let a2 = (a + 1.0) + (a - 1.0) * cos_w0 - two_sqrt_a_alpha;

        Self {
            b0: (b0 / a0) as f32,
            b1: (b1 / a0) as f32,
            b2: (b2 / a0) as f32,
            a1: (a1 / a0) as f32,
            a2: (a2 / a0) as f32,
        }
    }

    fn highshelf(freq: f64, sample_rate: f64, gain_db: f64) -> Self {
        let a = 10.0_f64.powf(gain_db / 40.0);
        let w0 = 2.0 * std::f64::consts::PI * freq / sample_rate;
        let cos_w0 = w0.cos();
        let sin_w0 = w0.sin();
        let alpha = sin_w0 / 2.0 * 2.0_f64.sqrt(); // S = 1.0
        let two_sqrt_a_alpha = 2.0 * a.sqrt() * alpha;

        let b0 = a * ((a + 1.0) + (a - 1.0) * cos_w0 + two_sqrt_a_alpha);
        let b1 = -2.0 * a * ((a - 1.0) + (a + 1.0) * cos_w0);
        let b2 = a * ((a + 1.0) + (a - 1.0) * cos_w0 - two_sqrt_a_alpha);
        let a0 = (a + 1.0) - (a - 1.0) * cos_w0 + two_sqrt_a_alpha;
        let a1 = 2.0 * ((a - 1.0) - (a + 1.0) * cos_w0);
        let a2 = (a + 1.0) - (a - 1.0) * cos_w0 - two_sqrt_a_alpha;

        Self {
            b0: (b0 / a0) as f32,
            b1: (b1 / a0) as f32,
            b2: (b2 / a0) as f32,
            a1: (a1 / a0) as f32,
            a2: (a2 / a0) as f32,
        }
    }

    fn peaking(freq: f64, sample_rate: f64, gain_db: f64, q: f64) -> Self {
        let a = 10.0_f64.powf(gain_db / 40.0);
        let w0 = 2.0 * std::f64::consts::PI * freq / sample_rate;
        let cos_w0 = w0.cos();
        let alpha = w0.sin() / (2.0 * q);

        let b0 = 1.0 + alpha * a;
        let b1 = -2.0 * cos_w0;
        let b2 = 1.0 - alpha * a;
        let a0 = 1.0 + alpha / a;
        let a1 = -2.0 * cos_w0;
        let a2 = 1.0 - alpha / a;

        Self {
            b0: (b0 / a0) as f32,
            b1: (b1 / a0) as f32,
            b2: (b2 / a0) as f32,
            a1: (a1 / a0) as f32,
            a2: (a2 / a0) as f32,
        }
    }
}

#[derive(Debug, Default, Clone, Copy)]
struct BiquadState {
    z1_l: f32,
    z2_l: f32,
    z1_r: f32,
    z2_r: f32,
}

impl BiquadState {
    #[inline]
    fn process(&mut self, c: &BiquadCoeffs, l: f32, r: f32) -> (f32, f32) {
        let yl = c.b0 * l + self.z1_l;
        self.z1_l = c.b1 * l - c.a1 * yl + self.z2_l;
        self.z2_l = c.b2 * l - c.a2 * yl;

        let yr = c.b0 * r + self.z1_r;
        self.z1_r = c.b1 * r - c.a1 * yr + self.z2_r;
        self.z2_r = c.b2 * r - c.a2 * yr;

        (yl, yr)
    }
}

#[derive(Debug, Clone, Copy)]
struct DspParams {
    eq_enabled: bool,
    preamp_gain: f32,
    bands: [BiquadCoeffs; 10],
    band_active: [bool; 10],
    loudness: bool,
    target_gain: f32,
}

impl Default for DspParams {
    fn default() -> Self {
        Self {
            eq_enabled: false,
            preamp_gain: 1.0,
            bands: [BiquadCoeffs::default(); 10],
            band_active: [false; 10],
            loudness: false,
            target_gain: 1.0,
        }
    }
}

/// Convert YouTube's `loudnessDb` (offset above -14 LUFS) into a linear gain multiplier.
/// Matches YouTube Music's attenuate-only behavior: tracks louder than target (`> 0 dB`)
/// are attenuated down to target, while quieter tracks (`<= 0 dB`) are left unboosted at `1.0`
/// to avoid clipping or raising the noise floor.
fn loudness_norm_gain(loudness_db: Option<f64>, enabled: bool) -> f32 {
    if !enabled {
        return 1.0;
    }
    match loudness_db {
        Some(db) if db.is_finite() && db > 0.0 => 10.0_f64.powf(-db.min(24.0) / 20.0) as f32,
        _ => 1.0,
    }
}

impl DspParams {
    fn build(
        eq: &EqConfig,
        volume: u8,
        muted: bool,
        track_loudness_db: Option<f64>,
        normalize_loudness: bool,
        sample_rate: u32,
    ) -> Self {
        let sr = f64::from(sample_rate.max(8000));
        let mut bands = [BiquadCoeffs::default(); 10];
        let mut band_active = [false; 10];

        if eq.enabled {
            for (i, &freq) in EQ_FREQS.iter().enumerate() {
                let g = eq.bands.get(i).copied().unwrap_or(0.0).clamp(-12.0, 12.0);
                if g.abs() >= 0.05 && freq < sr * 0.48 {
                    bands[i] = match i {
                        0 => BiquadCoeffs::lowshelf(freq, sr, g),
                        9 => BiquadCoeffs::highshelf(freq, sr, g),
                        _ => BiquadCoeffs::peaking(freq, sr, g, 1.0),
                    };
                    band_active[i] = true;
                }
            }
        }

        let preamp_gain = if eq.enabled && eq.preamp.abs() >= 0.05 {
            10.0_f64.powf(eq.preamp.clamp(-12.0, 12.0) / 20.0) as f32
        } else {
            1.0
        };

        let norm_gain = loudness_norm_gain(track_loudness_db, normalize_loudness);

        let target_gain = if muted {
            0.0
        } else {
            let v = f32::from(volume.min(100)) / 100.0;
            v * v * norm_gain
        };

        Self {
            eq_enabled: eq.enabled,
            preamp_gain,
            bands,
            band_active,
            loudness: eq.enabled && eq.loudness,
            target_gain,
        }
    }
}

struct RtDsp {
    params: DspParams,
    seen_version: u64,
    states: [BiquadState; 10],
    cur_gain: f32,
    rms_sq: f32,
    loudness_gain: f32,
}

impl RtDsp {
    fn new(params: DspParams, version: u64) -> Self {
        Self {
            cur_gain: params.target_gain,
            params,
            seen_version: version,
            states: [BiquadState::default(); 10],
            rms_sq: 0.04,
            loudness_gain: 1.0,
        }
    }

    fn process_interleaved(&mut self, buf: &mut [f32]) {
        let p = self.params;
        for frame in buf.as_chunks_mut::<2>().0 {
            let mut l = frame[0];
            let mut r = frame[1];

            if p.eq_enabled {
                l *= p.preamp_gain;
                r *= p.preamp_gain;
                for i in 0..10 {
                    if p.band_active[i] {
                        let (nl, nr) = self.states[i].process(&p.bands[i], l, r);
                        l = nl;
                        r = nr;
                    }
                }
            }

            if p.loudness {
                let energy = f32::midpoint(l * l, r * r);
                self.rms_sq += (energy - self.rms_sq) * 0.0001;
                let rms = self.rms_sq.sqrt().max(0.015);
                let desired = (0.18 / rms).clamp(0.4, 2.8);
                self.loudness_gain += (desired - self.loudness_gain) * 0.00005;
                l *= self.loudness_gain;
                r *= self.loudness_gain;
            }

            // Smooth volume / mute gain ramp
            self.cur_gain += (p.target_gain - self.cur_gain) * 0.002;
            l *= self.cur_gain;
            r *= self.cur_gain;

            // Soft-clip safety ceiling
            frame[0] = soft_clip(l);
            frame[1] = soft_clip(r);
        }
    }
}

#[inline]
fn soft_clip(x: f32) -> f32 {
    if x > 0.85 {
        0.85 + 0.14 * ((x - 0.85) / 0.14).tanh()
    } else if x < -0.85 {
        -0.85 + 0.14 * ((x + 0.85) / 0.14).tanh()
    } else {
        x
    }
}

// ---------------------------------------------------------------------------
// PipeWire Output Wrapper
// ---------------------------------------------------------------------------

struct SharedAudio {
    ring: SpscRing,
    dsp_params: Mutex<DspParams>,
    dsp_version: AtomicU64,
    played_frames: AtomicU64,
    paused: AtomicBool,
    rt_dsp: UnsafeCell<RtDsp>,
}

unsafe impl Sync for SharedAudio {}
unsafe impl Send for SharedAudio {}

unsafe extern "C" fn pw_fill_callback(userdata: *mut c_void, out: *mut c_float, frames: u32) {
    let shared = unsafe { &*(userdata as *const SharedAudio) };
    let sample_count = frames as usize * 2;
    let slice = unsafe { std::slice::from_raw_parts_mut(out, sample_count) };

    if shared.paused.load(Ordering::Acquire) {
        slice.fill(0.0);
        return;
    }

    let popped = shared.ring.pop(slice);
    if popped < sample_count {
        slice[popped..].fill(0.0);
    }

    let rt = unsafe { &mut *shared.rt_dsp.get() };
    let ver = shared.dsp_version.load(Ordering::Acquire);
    if ver != rt.seen_version
        && let Ok(guard) = shared.dsp_params.try_lock()
    {
        rt.params = *guard;
        rt.seen_version = ver;
    }

    if popped > 0 {
        rt.process_interleaved(&mut slice[..popped]);
        shared
            .played_frames
            .fetch_add((popped / 2) as u64, Ordering::Relaxed);
    }
}

struct PipeWireOut {
    raw: *mut SwampboxPw,
    shared: Box<SharedAudio>,
    sample_rate: u32,
}

impl PipeWireOut {
    fn open(sample_rate: u32, initial_params: DspParams, paused: bool) -> Result<Self> {
        let mut shared = Box::new(SharedAudio {
            ring: SpscRing::new(),
            dsp_params: Mutex::new(initial_params),
            dsp_version: AtomicU64::new(1),
            played_frames: AtomicU64::new(0),
            paused: AtomicBool::new(paused),
            rt_dsp: UnsafeCell::new(RtDsp::new(initial_params, 1)),
        });

        let userdata = std::ptr::from_mut::<SharedAudio>(&mut *shared).cast::<c_void>();
        let raw = unsafe { swampbox_pw_open(sample_rate, 2, pw_fill_callback, userdata) };
        if raw.is_null() {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("failed to open PipeWire playback stream at {sample_rate} Hz"),
            ));
        }
        if paused {
            unsafe { swampbox_pw_set_active(raw, 0) };
        }
        info!("PipeWire native playback stream opened ({sample_rate} Hz, stereo f32)");
        Ok(Self {
            raw,
            shared,
            sample_rate,
        })
    }

    fn set_active(&self, active: bool) {
        self.shared.paused.store(!active, Ordering::Release);
        unsafe { swampbox_pw_set_active(self.raw, i32::from(active)) };
    }

    fn update_dsp(&self, params: DspParams) {
        if let Ok(mut guard) = self.shared.dsp_params.lock() {
            *guard = params;
            self.shared.dsp_version.fetch_add(1, Ordering::Release);
        }
    }

    fn clear_ring(&self) {
        self.set_active(false);
        self.shared.ring.clear_when_stopped();
    }
}

impl Drop for PipeWireOut {
    fn drop(&mut self) {
        if !self.raw.is_null() {
            unsafe { swampbox_pw_close(self.raw) };
            self.raw = std::ptr::null_mut();
        }
    }
}

// ---------------------------------------------------------------------------
// HTTP Range MediaSource for Symphonia
// ---------------------------------------------------------------------------

fn cancelled_io_err() -> io::Error {
    // IMPORTANT: Never use `ErrorKind::Interrupted` here — Symphonia's
    // `MediaSourceStream` treats `Interrupted` as EINTR and retries `read()`
    // in a tight infinite loop, wedging the audio thread at 100% CPU.
    io::Error::new(io::ErrorKind::ConnectionAborted, "cancelled")
}

fn is_expired_status(status: reqwest::StatusCode) -> bool {
    status == reqwest::StatusCode::FORBIDDEN || status == reqwest::StatusCode::GONE
}

async fn wait_cancelled(cancel: &AtomicBool, notify: &Notify) {
    loop {
        let notified = notify.notified();
        tokio::pin!(notified);
        notified.as_mut().enable();
        if cancel.load(Ordering::Acquire) {
            return;
        }
        notified.await;
    }
}

struct HttpRangeSource {
    client: reqwest::Client,
    rt: TokioHandle,
    url: String,
    user_agent: String,
    cancel: Arc<AtomicBool>,
    cancel_notify: Arc<Notify>,
    pos: u64,
    total_len: Option<u64>,
    buf: Vec<u8>,
    buf_start: u64,
}

impl HttpRangeSource {
    fn open(
        client: reqwest::Client,
        rt: TokioHandle,
        url: String,
        user_agent: String,
        cancel: Arc<AtomicBool>,
        cancel_notify: Arc<Notify>,
    ) -> std::result::Result<Self, TrackErr> {
        let mut src = Self {
            client,
            rt,
            url,
            user_agent,
            cancel,
            cancel_notify,
            pos: 0,
            total_len: None,
            buf: Vec::new(),
            buf_start: 0,
        };
        src.fetch_chunk(0).map_err(|e| {
            if e.kind() == io::ErrorKind::PermissionDenied {
                TrackErr::Expired(format!("stream open failed: {e}"))
            } else {
                TrackErr::Failed(SwampboxError::new(
                    ErrorCode::AudioFailed,
                    format!("stream open failed: {e}"),
                ))
            }
        })?;
        Ok(src)
    }

    fn fetch_chunk(&mut self, offset: u64) -> io::Result<()> {
        if self.cancel.load(Ordering::Acquire) {
            return Err(cancelled_io_err());
        }
        if let Some(total) = self.total_len
            && offset >= total
        {
            self.buf.clear();
            self.buf_start = offset;
            return Ok(());
        }

        let end = match self.total_len {
            Some(total) => (offset + HTTP_CHUNK_BYTES - 1).min(total.saturating_sub(1)),
            None => offset + HTTP_CHUNK_BYTES - 1,
        };
        let range_hdr = format!("bytes={offset}-{end}");

        let mut last_err: Option<io::Error> = None;
        for attempt in 0..3u8 {
            if self.cancel.load(Ordering::Acquire) {
                return Err(cancelled_io_err());
            }

            let cancel = &self.cancel;
            let cancel_notify = &self.cancel_notify;
            let res = self.rt.block_on(async {
                let fetch_fut = async {
                    let resp = self
                        .client
                        .get(&self.url)
                        .header(USER_AGENT, &self.user_agent)
                        .header(RANGE, &range_hdr)
                        .send()
                        .await
                        .map_err(|e| io::Error::other(e.to_string()))?;

                    let status = resp.status();
                    if status == reqwest::StatusCode::RANGE_NOT_SATISFIABLE {
                        return Ok((Vec::new(), self.total_len));
                    }
                    if is_expired_status(status) {
                        return Err(io::Error::new(
                            io::ErrorKind::PermissionDenied,
                            format!("HTTP {status}"),
                        ));
                    }
                    if !status.is_success() {
                        return Err(io::Error::other(format!("HTTP {status}")));
                    }

                    let total = parse_content_range_total(
                        resp.headers()
                            .get(CONTENT_RANGE)
                            .and_then(|v| v.to_str().ok()),
                    )
                    .or_else(|| {
                        if status == reqwest::StatusCode::OK {
                            resp.headers()
                                .get(CONTENT_LENGTH)
                                .and_then(|v| v.to_str().ok())
                                .and_then(|s| s.parse::<u64>().ok())
                        } else {
                            None
                        }
                    });

                    let bytes = resp
                        .bytes()
                        .await
                        .map_err(|e| io::Error::other(e.to_string()))?;
                    Ok((bytes.to_vec(), total))
                };

                tokio::select! {
                    biased;
                    () = wait_cancelled(cancel, cancel_notify) => Err(cancelled_io_err()),
                    out = fetch_fut => out,
                }
            });

            match res {
                Ok((bytes, total)) => {
                    if let Some(t) = total {
                        self.total_len = Some(t);
                    }
                    self.buf = bytes;
                    self.buf_start = offset;
                    return Ok(());
                }
                Err(e) if e.kind() == io::ErrorKind::ConnectionAborted => {
                    return Err(e);
                }
                Err(e) if e.kind() == io::ErrorKind::PermissionDenied => {
                    warn!("HTTP range fetch rejected (expired stream URL): {e}");
                    return Err(e);
                }
                Err(e) => {
                    warn!("HTTP range fetch attempt {} failed: {e}", attempt + 1);
                    last_err = Some(e);
                    if attempt < 2 {
                        let backoff = Duration::from_millis(120 * u64::from(attempt + 1));
                        let aborted = self.rt.block_on(async {
                            tokio::select! {
                                biased;
                                () = wait_cancelled(cancel, cancel_notify) => true,
                                () = tokio::time::sleep(backoff) => false,
                            }
                        });
                        if aborted {
                            return Err(cancelled_io_err());
                        }
                    }
                }
            }
        }

        Err(last_err.unwrap_or_else(|| io::Error::other("HTTP range fetch failed")))
    }
}

fn parse_content_range_total(hdr: Option<&str>) -> Option<u64> {
    let s = hdr?;
    let (_, total) = s.rsplit_once('/')?;
    total.trim().parse::<u64>().ok()
}

impl Read for HttpRangeSource {
    fn read(&mut self, out: &mut [u8]) -> io::Result<usize> {
        if out.is_empty() {
            return Ok(0);
        }
        if self.cancel.load(Ordering::Acquire) {
            return Err(cancelled_io_err());
        }

        let buf_end = self.buf_start + self.buf.len() as u64;
        if self.pos < self.buf_start || self.pos >= buf_end {
            self.fetch_chunk(self.pos)?;
        }

        if self.buf.is_empty() {
            return Ok(0);
        }

        let rel = (self.pos - self.buf_start) as usize;
        let avail = self.buf.len().saturating_sub(rel);
        let n = out.len().min(avail);
        out[..n].copy_from_slice(&self.buf[rel..rel + n]);
        self.pos += n as u64;
        Ok(n)
    }
}

impl Seek for HttpRangeSource {
    fn seek(&mut self, style: SeekFrom) -> io::Result<u64> {
        let next = match style {
            SeekFrom::Start(p) => p,
            SeekFrom::Current(d) => {
                if d >= 0 {
                    self.pos.saturating_add(d as u64)
                } else {
                    self.pos.saturating_sub(d.unsigned_abs())
                }
            }
            SeekFrom::End(d) => {
                let total = self.total_len.ok_or_else(|| {
                    io::Error::new(io::ErrorKind::Unsupported, "unknown stream length")
                })?;
                if d >= 0 {
                    total.saturating_add(d as u64)
                } else {
                    total.saturating_sub(d.unsigned_abs())
                }
            }
        };
        self.pos = next;
        Ok(next)
    }
}

impl MediaSource for HttpRangeSource {
    fn is_seekable(&self) -> bool {
        self.total_len.is_some()
    }

    fn byte_len(&self) -> Option<u64> {
        self.total_len
    }
}

// ---------------------------------------------------------------------------
// Track Decoder & Playback Thread
// ---------------------------------------------------------------------------

#[derive(Debug)]
enum TrackErr {
    Expired(String),
    Failed(SwampboxError),
}

fn symph_to_track_err(ctx: &str, e: &SymphError) -> TrackErr {
    if let SymphError::IoError(io_e) = e
        && io_e.kind() == io::ErrorKind::PermissionDenied
    {
        return TrackErr::Expired(format!("{ctx}: {io_e}"));
    }
    TrackErr::Failed(SwampboxError::new(
        ErrorCode::AudioFailed,
        format!("{ctx}: {e}"),
    ))
}

enum TrackDecoder {
    Opus(OpusDec),
    Symphonia {
        decoder: Box<dyn Decoder>,
        sample_buf: Option<SampleBuffer<f32>>,
        interleaved: Vec<f32>,
    },
}

struct ActiveTrack {
    format: Box<dyn FormatReader>,
    track_id: u32,
    decoder: TrackDecoder,
    sample_rate: u32,
    duration_secs: f64,
    seek_base_secs: f64,
    decoder_eof: bool,
    ended_emitted: bool,
    pending_pcm: Vec<f32>,
    pending_offset: usize,
}

impl ActiveTrack {
    fn open(
        client: &reqwest::Client,
        rt: &TokioHandle,
        url: String,
        user_agent: String,
        cancel: Arc<AtomicBool>,
        cancel_notify: Arc<Notify>,
        seek_secs: f64,
    ) -> std::result::Result<Self, TrackErr> {
        let src = HttpRangeSource::open(
            client.clone(),
            rt.clone(),
            url,
            user_agent,
            cancel,
            cancel_notify,
        )?;
        let mss = MediaSourceStream::new(Box::new(src), MediaSourceStreamOptions::default());

        let probed = symphonia::default::get_probe()
            .format(
                &Hint::new(),
                mss,
                &FormatOptions {
                    enable_gapless: true,
                    ..FormatOptions::default()
                },
                &MetadataOptions::default(),
            )
            .map_err(|e| symph_to_track_err("probe failed", &e))?;

        let format = probed.format;
        let track = format
            .default_track()
            .or_else(|| {
                format
                    .tracks()
                    .iter()
                    .find(|t| t.codec_params.codec != CODEC_TYPE_NULL)
            })
            .ok_or_else(|| {
                TrackErr::Failed(SwampboxError::new(
                    ErrorCode::AudioFailed,
                    "no audio track in stream",
                ))
            })?;

        let track_id = track.id;
        let params = track.codec_params.clone();
        let is_opus = params.codec == CODEC_TYPE_OPUS;

        let sample_rate = if is_opus {
            48_000
        } else {
            params.sample_rate.unwrap_or(44_100)
        };

        let duration_secs = params
            .n_frames
            .and_then(|frames| params.time_base.map(|tb| tb.calc_time(frames)))
            .map_or(0.0, |t| t.seconds as f64 + t.frac);

        let decoder = if is_opus {
            TrackDecoder::Opus(OpusDec::new().map_err(TrackErr::Failed)?)
        } else {
            let dec = symphonia::default::get_codecs()
                .make(&params, &DecoderOptions::default())
                .map_err(|e| {
                    TrackErr::Failed(SwampboxError::new(
                        ErrorCode::AudioFailed,
                        format!("codec init failed: {e}"),
                    ))
                })?;
            TrackDecoder::Symphonia {
                decoder: dec,
                sample_buf: None,
                interleaved: Vec::new(),
            }
        };

        let mut active = Self {
            format,
            track_id,
            decoder,
            sample_rate,
            duration_secs,
            seek_base_secs: 0.0,
            decoder_eof: false,
            ended_emitted: false,
            pending_pcm: Vec::new(),
            pending_offset: 0,
        };

        if seek_secs > 0.25
            && let Err(TrackErr::Expired(msg)) = active.seek(seek_secs)
        {
            return Err(TrackErr::Expired(msg));
        }

        Ok(active)
    }

    fn seek(&mut self, secs: f64) -> std::result::Result<f64, TrackErr> {
        let clamped = if self.duration_secs > 0.0 {
            secs.clamp(0.0, self.duration_secs)
        } else {
            secs.max(0.0)
        };
        let whole = clamped.trunc() as u64;
        let frac = clamped.fract();
        let seeked = self
            .format
            .seek(
                SeekMode::Accurate,
                SeekTo::Time {
                    time: Time::new(whole, frac),
                    track_id: Some(self.track_id),
                },
            )
            .map_err(|e| symph_to_track_err("seek failed", &e))?;

        if let TrackDecoder::Symphonia { decoder, .. } = &mut self.decoder {
            decoder.reset();
        }
        self.pending_pcm.clear();
        self.pending_offset = 0;
        self.decoder_eof = false;
        self.ended_emitted = false;

        let actual = self
            .format
            .tracks()
            .iter()
            .find(|t| t.id == self.track_id)
            .and_then(|t| t.codec_params.time_base)
            .map_or(clamped, |tb| {
                let t = tb.calc_time(seeked.actual_ts);
                t.seconds as f64 + t.frac
            });

        self.seek_base_secs = actual;
        Ok(actual)
    }

    /// Decode the next audio packet into `self.pending_pcm`. Returns `Ok(false)` on EOF.
    fn decode_next_packet(&mut self) -> std::result::Result<bool, TrackErr> {
        loop {
            let packet = match self.format.next_packet() {
                Ok(p) => p,
                Err(SymphError::IoError(e)) if e.kind() == io::ErrorKind::UnexpectedEof => {
                    self.decoder_eof = true;
                    return Ok(false);
                }
                Err(SymphError::IoError(e)) if e.kind() == io::ErrorKind::ConnectionAborted => {
                    return Ok(false);
                }
                Err(SymphError::ResetRequired) => {
                    if let TrackDecoder::Symphonia { decoder, .. } = &mut self.decoder {
                        decoder.reset();
                    }
                    continue;
                }
                Err(e) => {
                    return Err(symph_to_track_err("demux error", &e));
                }
            };

            if packet.track_id() != self.track_id {
                continue;
            }

            match &mut self.decoder {
                TrackDecoder::Opus(dec) => {
                    let pcm = dec.decode(packet.buf()).map_err(TrackErr::Failed)?;
                    if !pcm.is_empty() {
                        self.pending_pcm.clear();
                        self.pending_pcm.extend_from_slice(pcm);
                        self.pending_offset = 0;
                        return Ok(true);
                    }
                }
                TrackDecoder::Symphonia {
                    decoder,
                    sample_buf,
                    interleaved,
                } => {
                    let decoded = match decoder.decode(&packet) {
                        Ok(d) => d,
                        Err(SymphError::DecodeError(msg)) => {
                            debug!("skipping corrupt audio frame: {msg}");
                            continue;
                        }
                        Err(e) => {
                            return Err(TrackErr::Failed(SwampboxError::new(
                                ErrorCode::AudioFailed,
                                format!("decode error: {e}"),
                            )));
                        }
                    };
                    let spec = *decoded.spec();
                    let channels = spec.channels.count().max(1);
                    let capacity = decoded.capacity() as u64;
                    let sbuf =
                        sample_buf.get_or_insert_with(|| SampleBuffer::<f32>::new(capacity, spec));
                    if sbuf.capacity() < decoded.frames() * channels {
                        *sbuf = SampleBuffer::<f32>::new(capacity, spec);
                    }
                    sbuf.copy_interleaved_ref(decoded);
                    let raw = sbuf.samples();
                    if raw.is_empty() {
                        continue;
                    }

                    interleaved.clear();
                    if channels == 2 {
                        interleaved.extend_from_slice(raw);
                    } else if channels == 1 {
                        interleaved.reserve(raw.len() * 2);
                        for &s in raw {
                            interleaved.push(s);
                            interleaved.push(s);
                        }
                    } else {
                        for frame in raw.chunks_exact(channels) {
                            interleaved.push(frame[0]);
                            interleaved.push(frame[1]);
                        }
                    }

                    self.pending_pcm.clear();
                    self.pending_pcm.extend_from_slice(interleaved);
                    self.pending_offset = 0;
                    return Ok(true);
                }
            }
        }
    }
}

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
    let mut track_loudness_db: Option<f64> = None;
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
                                match PipeWireOut::open(sr, dsp, paused) {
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
                                        if pushed == 0 {
                                            break;
                                        }
                                    } else {
                                        match track.decode_next_packet() {
                                            Ok(true) => {}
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
                PlayerCmd::Stop => {
                    if let Some(tok) = prefetch_cancel.take() {
                        tok.cancel();
                    }
                    prefetch_gen = prefetch_gen.wrapping_add(1);
                    prefetch_in_flight_vid = None;
                    prefetched = None;
                    pending_transition = None;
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
        if let (Some(track), Some(pw)) = (&mut active, &pw_out)
            && !paused
        {
            let mut decoded_any = false;

            while pw.shared.ring.available_write() >= 4096 {
                if track.pending_offset < track.pending_pcm.len() {
                    let pushed = pw
                        .shared
                        .ring
                        .push(&track.pending_pcm[track.pending_offset..]);
                    track.pending_offset += pushed;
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
                        pending_transition = None;
                        paused = true;
                        break;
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
                        match PipeWireOut::open(sr, dsp, paused) {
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
                                        if pushed == 0 {
                                            break;
                                        }
                                    } else if !matches!(next.track.decode_next_packet(), Ok(true)) {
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_content_range_total() {
        assert_eq!(
            parse_content_range_total(Some("bytes 0-262143/5432100")),
            Some(5_432_100)
        );
        assert_eq!(parse_content_range_total(Some("bytes 0-100/*")), None);
        assert_eq!(parse_content_range_total(None), None);
    }

    #[test]
    fn dsp_params_flat_by_default() {
        let p = DspParams::build(&EqConfig::default(), 100, false, None, true, 48_000);
        assert!(!p.eq_enabled);
        assert!(p.band_active.iter().all(|&a| !a));
        assert!((p.target_gain - 1.0).abs() < 1e-6);
    }

    #[test]
    fn loudness_normalization_attenuates_loud_tracks_only() {
        // +6 dB above -14 LUFS -> ~0.5012x linear gain
        assert!((loudness_norm_gain(Some(6.0), true) - 0.501_187_2).abs() < 1e-4);
        let loud = DspParams::build(&EqConfig::default(), 100, false, Some(6.0), true, 48_000);
        assert!((loud.target_gain - 0.501_187_2).abs() < 1e-4);

        // Quiet track (-7.7 dB) -> unboosted (1.0)
        assert!((loudness_norm_gain(Some(-7.7), true) - 1.0).abs() < 1e-6);
        let quiet = DspParams::build(&EqConfig::default(), 100, false, Some(-7.7), true, 48_000);
        assert!((quiet.target_gain - 1.0).abs() < 1e-6);

        // Disabled -> 1.0 even for loud track
        let disabled = DspParams::build(&EqConfig::default(), 100, false, Some(6.0), false, 48_000);
        assert!((disabled.target_gain - 1.0).abs() < 1e-6);

        // Combines cleanly with volume (50% -> 0.25) and clamps extreme metadata
        let extreme = DspParams::build(&EqConfig::default(), 50, false, Some(100.0), true, 48_000);
        let expected_clamped = 10.0_f32.powf(-24.0 / 20.0);
        assert!((extreme.target_gain - 0.25 * expected_clamped).abs() < 1e-5);

        // Muted always zeroes target_gain
        let muted = DspParams::build(&EqConfig::default(), 100, true, Some(6.0), true, 48_000);
        assert!((muted.target_gain - 0.0).abs() < 1e-6);
    }

    #[test]
    fn dsp_biquad_processes_without_nan() {
        let mut bands = [0.0; 10];
        bands[0] = 6.0;
        bands[5] = -4.0;
        bands[9] = 5.0;
        let eq = EqConfig {
            enabled: true,
            bands,
            preamp: -1.5,
            loudness: true,
        };
        let params = DspParams::build(&eq, 80, false, Some(3.5), true, 48_000);
        assert!(params.band_active[0]);
        assert!(params.band_active[5]);
        assert!(params.band_active[9]);

        let mut rt = RtDsp::new(params, 1);
        let mut buf = vec![0.25f32; 2048];
        rt.process_interleaved(&mut buf);
        assert!(buf.iter().all(|s| s.is_finite() && s.abs() <= 1.0));
    }

    #[test]
    fn spsc_ring_roundtrip() {
        let ring = SpscRing::new();
        let src: Vec<f32> = (0..1000).map(|i| i as f32 * 0.001).collect();
        assert_eq!(ring.push(&src), 1000);
        assert_eq!(ring.available_read(), 1000);
        let mut dst = vec![0.0f32; 1000];
        assert_eq!(ring.pop(&mut dst), 1000);
        assert_eq!(src, dst);
        assert_eq!(ring.available_read(), 0);
    }

    #[test]
    fn cancelled_io_err_is_not_interrupted() {
        let err = cancelled_io_err();
        assert_ne!(err.kind(), io::ErrorKind::Interrupted);
        assert_eq!(err.kind(), io::ErrorKind::ConnectionAborted);
    }

    #[test]
    fn expired_http_status_matches_403_and_410() {
        assert!(is_expired_status(reqwest::StatusCode::FORBIDDEN));
        assert!(is_expired_status(reqwest::StatusCode::GONE));
        assert!(!is_expired_status(reqwest::StatusCode::OK));
        assert!(!is_expired_status(
            reqwest::StatusCode::INTERNAL_SERVER_ERROR
        ));
    }

    #[test]
    fn cancelled_media_source_stream_exits_without_spinning() {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let cancel = Arc::new(AtomicBool::new(true));
        let src = HttpRangeSource {
            client: reqwest::Client::new(),
            rt: rt.handle().clone(),
            url: "http://127.0.0.1:1/unused".to_string(),
            user_agent: "test".to_string(),
            cancel,
            cancel_notify: Arc::new(Notify::new()),
            pos: 0,
            total_len: Some(1024),
            buf: Vec::new(),
            buf_start: 0,
        };
        let mut mss = MediaSourceStream::new(Box::new(src), MediaSourceStreamOptions::default());
        let err = symphonia::core::io::ReadBytes::read_byte(&mut mss).unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::ConnectionAborted);
    }
}
