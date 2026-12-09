#![allow(unsafe_code)]

use std::ffi::{CStr, c_float, c_int, c_uchar, c_uint, c_void};
use std::fs::File;
use std::io::BufReader;
use std::path::Path;
use std::sync::OnceLock;

use log::debug;
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::runtime::Handle as TokioHandle;

use super::demux::{AudioCodec, Demuxer, ReadSeek};
use super::dsp::{
    SILENCE_THRESHOLD, apply_fade_in, find_first_non_silent_frame, update_trailing_silence,
};
use super::http_source::{CancelToken, HttpRangeSource, TrackErr};
use crate::http::HttpClient;

/// Maximum Opus frame size (120 ms @ 48 kHz).
const OPUS_MAX_FRAME_SAMPLES: c_int = 5760;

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
    pre_skip_rem: usize,
}

// SAFETY: `OpusDec` holds no thread-local state and is only ever accessed by its single owner.
unsafe impl Send for OpusDec {}

impl OpusDec {
    fn new(pre_skip: u16) -> Result<Self> {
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
            pre_skip_rem: usize::from(pre_skip),
        })
    }

    fn reset(&mut self) {
        self.pre_skip_rem = 0;
        if let Ok(fresh) = Self::new(0) {
            let old = std::mem::replace(&mut self.raw, fresh.raw);
            std::mem::forget(fresh);
            if !old.is_null() {
                unsafe { opus_decoder_destroy(old) };
            }
        }
    }

    fn decode(&mut self, packet: &[u8], out: &mut Vec<f32>) -> Result<bool> {
        let Ok(pkt_len) = c_int::try_from(packet.len()) else {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                "opus packet too large",
            ));
        };
        out.resize(OPUS_MAX_FRAME_SAMPLES as usize * 2, 0.0);
        let frames = unsafe {
            opus_decode_float(
                self.raw,
                packet.as_ptr(),
                pkt_len,
                out.as_mut_ptr(),
                OPUS_MAX_FRAME_SAMPLES,
                0,
            )
        };
        if frames < 0 {
            out.clear();
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("opus_decode_float error: {frames}"),
            ));
        }
        let nframes = frames as usize;
        out.truncate(nframes * 2);
        if self.pre_skip_rem > 0 {
            let skip = self.pre_skip_rem.min(nframes);
            self.pre_skip_rem -= skip;
            if skip > 0 {
                out.drain(..skip * 2);
            }
        }
        Ok(!out.is_empty())
    }
}

impl Drop for OpusDec {
    fn drop(&mut self) {
        if !self.raw.is_null() {
            unsafe { opus_decoder_destroy(self.raw) };
        }
    }
}

// ---------------------------------------------------------------------------
// Lazy dlopen("libfdk-aac.so.2") FFI (0 KB overhead for Opus playback)
// ---------------------------------------------------------------------------

const TT_MP4_RAW: c_int = 0;
const AAC_DEC_OK: c_int = 0;
const AAC_DEC_NOT_ENOUGH_BITS: c_int = 0x1002;
const AACDEC_CLRHIST: c_uint = 8;
const AAC_PCM_BUF_SAMPLES: usize = 4096 * 8;

#[repr(C)]
struct FdkStreamInfoHead {
    sample_rate: c_int,
    frame_size: c_int,
    num_channels: c_int,
}

type FnAacOpen = unsafe extern "C" fn(c_int, c_uint) -> *mut c_void;
type FnAacConfigRaw = unsafe extern "C" fn(*mut c_void, *const *const u8, *const c_uint) -> c_int;
type FnAacFill =
    unsafe extern "C" fn(*mut c_void, *const *const u8, *const c_uint, *mut c_uint) -> c_int;
type FnAacDecode = unsafe extern "C" fn(*mut c_void, *mut i16, c_int, c_uint) -> c_int;
type FnAacStreamInfo = unsafe extern "C" fn(*mut c_void) -> *const FdkStreamInfoHead;
type FnAacClose = unsafe extern "C" fn(*mut c_void);

struct FdkApi {
    open: FnAacOpen,
    config_raw: FnAacConfigRaw,
    fill: FnAacFill,
    decode_frame: FnAacDecode,
    get_stream_info: FnAacStreamInfo,
    close: FnAacClose,
}

static FDK_API: OnceLock<std::result::Result<FdkApi, String>> = OnceLock::new();

fn load_fdk_api() -> Result<&'static FdkApi> {
    let res = FDK_API.get_or_init(|| {
        unsafe fn sym<T: Copy>(handle: *mut c_void, name: &CStr) -> std::result::Result<T, String> {
            let ptr = unsafe { libc::dlsym(handle, name.as_ptr()) };
            if ptr.is_null() {
                return Err(format!("missing symbol {}", name.to_string_lossy()));
            }
            Ok(unsafe { std::mem::transmute_copy(&ptr) })
        }

        let handle = unsafe {
            let mut h = libc::dlopen(
                c"libfdk-aac.so.2".as_ptr(),
                libc::RTLD_LAZY | libc::RTLD_LOCAL,
            );
            if h.is_null() {
                h = libc::dlopen(
                    c"libfdk-aac.so".as_ptr(),
                    libc::RTLD_LAZY | libc::RTLD_LOCAL,
                );
            }
            h
        };
        if handle.is_null() {
            return Err("libfdk-aac.so.2 not found (install libfdk-aac for AAC streams)".into());
        }
        unsafe {
            Ok(FdkApi {
                open: sym(handle, c"aacDecoder_Open")?,
                config_raw: sym(handle, c"aacDecoder_ConfigRaw")?,
                fill: sym(handle, c"aacDecoder_Fill")?,
                decode_frame: sym(handle, c"aacDecoder_DecodeFrame")?,
                get_stream_info: sym(handle, c"aacDecoder_GetStreamInfo")?,
                close: sym(handle, c"aacDecoder_Close")?,
            })
        }
    });
    res.as_ref()
        .map_err(|msg| SwampboxError::new(ErrorCode::AudioFailed, msg.clone()))
}

struct FdkAacDec {
    api: &'static FdkApi,
    handle: *mut c_void,
    pcm_i16: Vec<i16>,
    clear_next: bool,
}

// SAFETY: `FdkAacDec` is exclusively owned by the audio thread.
unsafe impl Send for FdkAacDec {}

impl FdkAacDec {
    fn new(asc: &[u8]) -> Result<Self> {
        let api = load_fdk_api()?;
        let handle = unsafe { (api.open)(TT_MP4_RAW, 1) };
        if handle.is_null() {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                "aacDecoder_Open failed",
            ));
        }
        if !asc.is_empty() {
            let ptr = asc.as_ptr();
            let len = asc.len() as c_uint;
            let err = unsafe { (api.config_raw)(handle, &raw const ptr, &raw const len) };
            if err != AAC_DEC_OK {
                unsafe { (api.close)(handle) };
                return Err(SwampboxError::new(
                    ErrorCode::AudioFailed,
                    format!("aacDecoder_ConfigRaw failed: 0x{err:x}"),
                ));
            }
        }
        Ok(Self {
            api,
            handle,
            pcm_i16: vec![0i16; AAC_PCM_BUF_SAMPLES],
            clear_next: false,
        })
    }

    fn reset(&mut self) {
        self.clear_next = true;
    }

    fn decode(&mut self, packet: &[u8], out: &mut Vec<f32>) -> bool {
        const SCALE: f32 = 1.0 / 32768.0;
        if packet.is_empty() {
            return false;
        }
        let ptr = packet.as_ptr();
        let buf_size = packet.len() as c_uint;
        let mut valid = buf_size;
        let fill_err = unsafe {
            (self.api.fill)(
                self.handle,
                &raw const ptr,
                &raw const buf_size,
                &raw mut valid,
            )
        };
        if fill_err != AAC_DEC_OK {
            debug!("aacDecoder_Fill error: 0x{fill_err:x}");
            return false;
        }

        let flags = if std::mem::take(&mut self.clear_next) {
            AACDEC_CLRHIST
        } else {
            0
        };
        let buf_len = c_int::try_from(self.pcm_i16.len()).unwrap_or(c_int::MAX);
        let dec_err = unsafe {
            (self.api.decode_frame)(self.handle, self.pcm_i16.as_mut_ptr(), buf_len, flags)
        };
        if dec_err == AAC_DEC_NOT_ENOUGH_BITS {
            return false;
        }
        if dec_err != AAC_DEC_OK {
            debug!("skipping corrupt AAC frame: 0x{dec_err:x}");
            return false;
        }

        let info_ptr = unsafe { (self.api.get_stream_info)(self.handle) };
        if info_ptr.is_null() {
            return false;
        }
        let (frame_size, channels) = unsafe {
            let si = &*info_ptr;
            (
                si.frame_size.max(0) as usize,
                si.num_channels.max(1) as usize,
            )
        };
        let total = frame_size.saturating_mul(channels);
        if total == 0 || total > self.pcm_i16.len() {
            return false;
        }

        let raw = &self.pcm_i16[..total];
        out.clear();
        out.reserve(frame_size * 2);
        if channels == 2 {
            for &s in raw {
                out.push(f32::from(s) * SCALE);
            }
        } else if channels == 1 {
            for &s in raw {
                let f = f32::from(s) * SCALE;
                out.push(f);
                out.push(f);
            }
        } else {
            for frame in raw.chunks_exact(channels) {
                out.push(f32::from(frame[0]) * SCALE);
                out.push(f32::from(frame[1]) * SCALE);
            }
        }
        !out.is_empty()
    }
}

impl Drop for FdkAacDec {
    fn drop(&mut self) {
        if !self.handle.is_null() {
            unsafe { (self.api.close)(self.handle) };
        }
    }
}

// ---------------------------------------------------------------------------
// ActiveTrack
// ---------------------------------------------------------------------------

const OUTPUT_SAMPLE_RATE: u32 = 48_000;

/// 4-point Catmull-Rom cubic Hermite stereo resampler to 48 kHz so 44.1 kHz AAC tracks
/// crossfade seamlessly with 48 kHz Opus tracks without reopening PipeWire.
struct StereoResampler {
    step: f64,
    pos: f64,
    // Sliding window of input stereo frames (3-frame history kept across packet boundaries).
    hist: Vec<f32>,
    raw_scratch: Vec<f32>,
}

impl StereoResampler {
    fn new(in_rate: u32) -> Self {
        Self {
            step: f64::from(in_rate.max(1)) / f64::from(OUTPUT_SAMPLE_RATE),
            pos: 1.0,
            hist: vec![0.0; 6], // 3 stereo frames of zero history
            raw_scratch: Vec::new(),
        }
    }

    fn reset(&mut self) {
        self.pos = 1.0;
        self.hist.clear();
        self.hist.resize(6, 0.0);
    }

    fn resample(&mut self, input: &[f32], out: &mut Vec<f32>) {
        out.clear();
        if input.len() < 2 {
            return;
        }
        self.hist.extend_from_slice(input);
        let frames = self.hist.len() / 2;
        if frames < 4 {
            return;
        }
        let max_pos = (frames - 2) as f64;
        let est = ((max_pos - self.pos) / self.step).max(0.0) as usize + 4;
        out.reserve(est * 2);

        while self.pos < max_pos {
            let idx = self.pos as usize;
            let t = (self.pos - idx as f64) as f32;
            let i0 = (idx - 1) * 2;
            let i1 = idx * 2;
            let i2 = (idx + 1) * 2;
            let i3 = (idx + 2) * 2;
            for ch in 0..2 {
                let y0 = self.hist[i0 + ch];
                let y1 = self.hist[i1 + ch];
                let y2 = self.hist[i2 + ch];
                let y3 = self.hist[i3 + ch];
                let c0 = y1;
                let c1 = 0.5 * (y2 - y0);
                let c2 = y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
                let c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
                out.push(((c3 * t + c2) * t + c1) * t + c0);
            }
            self.pos += self.step;
        }

        let consume = (self.pos as usize).saturating_sub(1).min(frames - 3);
        if consume > 0 {
            self.hist.drain(..consume * 2);
            self.pos -= consume as f64;
        }
    }
}

enum TrackDecoder {
    Opus(OpusDec),
    Aac(FdkAacDec),
}

pub(crate) struct ActiveTrack {
    demux: Demuxer,
    decoder: TrackDecoder,
    resampler: Option<StereoResampler>,
    pub(crate) sample_rate: u32,
    pub(crate) duration_secs: f64,
    pub(crate) seek_base_secs: f64,
    pub(crate) decoded_frames: u64,
    leading_trimmed: bool,
    leading_skipped_frames: u64,
    fade_in_offset: usize,
    fade_in_total: usize,
    trailing_silent_frames: u64,
    pub(crate) decoder_eof: bool,
    pub(crate) ended_emitted: bool,
    pending_pcm: Vec<f32>,
    pending_offset: usize,
}

impl ActiveTrack {
    pub(crate) fn open(
        client: &HttpClient,
        rt: &TokioHandle,
        url: String,
        user_agent: String,
        cancel: CancelToken,
        seek_secs: f64,
    ) -> std::result::Result<Self, TrackErr> {
        let src: Box<dyn ReadSeek> = if let Some(local_path) = url.strip_prefix("file://") {
            let file = File::open(Path::new(local_path))
                .map_err(|e| TrackErr::failed(format!("open offline file: {e}")))?;
            Box::new(BufReader::with_capacity(64 * 1024, file))
        } else {
            Box::new(HttpRangeSource::open(
                client.clone(),
                rt.clone(),
                url,
                user_agent,
                cancel,
            )?)
        };

        let demux = Demuxer::open(src)?;
        let info = demux.info().clone();
        let decoder = match &info.codec {
            AudioCodec::Opus { pre_skip } => {
                TrackDecoder::Opus(OpusDec::new(*pre_skip).map_err(TrackErr::Failed)?)
            }
            AudioCodec::Aac {
                audio_specific_config,
            } => {
                TrackDecoder::Aac(FdkAacDec::new(audio_specific_config).map_err(TrackErr::Failed)?)
            }
        };

        let resampler = (info.sample_rate != OUTPUT_SAMPLE_RATE)
            .then(|| StereoResampler::new(info.sample_rate));

        let mut active = Self {
            demux,
            decoder,
            resampler,
            sample_rate: OUTPUT_SAMPLE_RATE,
            duration_secs: info.duration_secs,
            seek_base_secs: 0.0,
            decoded_frames: 0,
            leading_trimmed: seek_secs > 0.25,
            leading_skipped_frames: 0,
            fade_in_offset: 0,
            fade_in_total: 0,
            trailing_silent_frames: 0,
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

    pub(crate) fn pending(&self) -> &[f32] {
        &self.pending_pcm[self.pending_offset..]
    }

    pub(crate) fn consume_pending(&mut self, samples: usize) {
        self.pending_offset += samples;
        self.decoded_frames = self.decoded_frames.saturating_add((samples / 2) as u64);
    }

    pub(crate) fn seek(&mut self, secs: f64) -> std::result::Result<f64, TrackErr> {
        let clamped = if self.duration_secs > 0.0 {
            secs.clamp(0.0, self.duration_secs)
        } else {
            secs.max(0.0)
        };
        let actual = self.demux.seek(clamped)?;

        match &mut self.decoder {
            TrackDecoder::Opus(d) => d.reset(),
            TrackDecoder::Aac(d) => d.reset(),
        }
        if let Some(rs) = &mut self.resampler {
            rs.reset();
        }
        self.pending_pcm.clear();
        self.pending_offset = 0;
        self.decoded_frames = 0;
        self.leading_trimmed = true;
        self.leading_skipped_frames = 0;
        self.fade_in_offset = 0;
        self.fade_in_total = 0;
        self.trailing_silent_frames = 0;
        self.decoder_eof = false;
        self.ended_emitted = false;
        self.seek_base_secs = actual;
        Ok(actual)
    }

    pub(crate) fn decoded_position_secs(&self) -> f64 {
        self.seek_base_secs + (self.decoded_frames as f64 / f64::from(self.sample_rate))
    }

    /// Ensure `self.pending()` is non-empty, decoding and applying optional silence trimming
    /// until PCM is ready or EOF/cancellation is reached. Returns `Ok(true)` if PCM is available.
    pub(crate) fn ensure_pcm(
        &mut self,
        trim_silence: bool,
        allow_trailing_trim: bool,
    ) -> std::result::Result<bool, TrackErr> {
        while self.pending_offset >= self.pending_pcm.len() {
            if self.decoder_eof || !self.decode_next_packet()? {
                return Ok(false);
            }
            self.apply_silence_trim(trim_silence, allow_trailing_trim);
        }
        Ok(true)
    }

    fn apply_silence_trim(&mut self, trim_enabled: bool, allow_trailing_trim: bool) {
        if !trim_enabled {
            self.leading_trimmed = true;
            self.trailing_silent_frames = 0;
            return;
        }
        if self.pending_offset >= self.pending_pcm.len() {
            return;
        }

        if !self.leading_trimmed {
            let max_skip = u64::from(self.sample_rate) * 15;
            let mut apply_fade = false;
            match find_first_non_silent_frame(self.pending(), SILENCE_THRESHOLD) {
                None => {
                    let pkt_frames = (self.pending().len() / 2) as u64;
                    if self.leading_skipped_frames.saturating_add(pkt_frames) <= max_skip {
                        self.leading_skipped_frames =
                            self.leading_skipped_frames.saturating_add(pkt_frames);
                        self.pending_offset = self.pending_pcm.len();
                        return;
                    }
                    self.leading_trimmed = true;
                }
                Some(first_frame) => {
                    self.leading_skipped_frames = self
                        .leading_skipped_frames
                        .saturating_add(first_frame as u64);
                    self.pending_offset += first_frame * 2;
                    self.leading_trimmed = true;
                    apply_fade = true;
                }
            }
            if self.leading_skipped_frames > 0 {
                self.seek_base_secs +=
                    self.leading_skipped_frames as f64 / f64::from(self.sample_rate);
                if apply_fade {
                    self.fade_in_total = (self.sample_rate as usize / 200).max(1);
                    self.fade_in_offset = 0;
                }
            }
        }

        if self.fade_in_offset < self.fade_in_total && self.pending_offset < self.pending_pcm.len()
        {
            let slice = &mut self.pending_pcm[self.pending_offset..];
            apply_fade_in(slice, self.fade_in_offset, self.fade_in_total);
            self.fade_in_offset = self.fade_in_offset.saturating_add(slice.len() / 2);
        }

        if allow_trailing_trim
            && self.leading_trimmed
            && self.duration_secs > 10.0
            && self.pending_offset < self.pending_pcm.len()
        {
            let pos = self.decoded_position_secs();
            if pos >= self.duration_secs - 15.0 {
                self.trailing_silent_frames = update_trailing_silence(
                    self.pending(),
                    SILENCE_THRESHOLD,
                    self.trailing_silent_frames,
                );
                let trigger_frames = (u64::from(self.sample_rate) * 2) / 5;
                if self.trailing_silent_frames >= trigger_frames {
                    debug!(
                        "trimming trailing silence at {:.2}s / {:.2}s",
                        pos, self.duration_secs
                    );
                    self.decoder_eof = true;
                    self.pending_offset = self.pending_pcm.len();
                }
            } else {
                self.trailing_silent_frames = 0;
            }
        }
    }

    fn decode_next_packet(&mut self) -> std::result::Result<bool, TrackErr> {
        loop {
            let Some(packet) = self.demux.next_packet()? else {
                self.decoder_eof = true;
                return Ok(false);
            };

            let produced = if let Some(rs) = &mut self.resampler {
                let raw = match &mut self.decoder {
                    TrackDecoder::Opus(dec) => dec
                        .decode(&packet.data, &mut rs.raw_scratch)
                        .map_err(TrackErr::Failed)?,
                    TrackDecoder::Aac(dec) => dec.decode(&packet.data, &mut rs.raw_scratch),
                };
                if raw {
                    let mut tmp = std::mem::take(&mut rs.raw_scratch);
                    rs.resample(&tmp, &mut self.pending_pcm);
                    tmp.clear();
                    rs.raw_scratch = tmp;
                    !self.pending_pcm.is_empty()
                } else {
                    false
                }
            } else {
                match &mut self.decoder {
                    TrackDecoder::Opus(dec) => dec
                        .decode(&packet.data, &mut self.pending_pcm)
                        .map_err(TrackErr::Failed)?,
                    TrackDecoder::Aac(dec) => dec.decode(&packet.data, &mut self.pending_pcm),
                }
            };
            if produced {
                self.pending_offset = 0;
                return Ok(true);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn verify_real_file(path: &str, expect_rate: u32) {
        if !Path::new(path).is_file() {
            return;
        }
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let client = HttpClient::new();
        let mut track = ActiveTrack::open(
            &client,
            rt.handle(),
            format!("file://{path}"),
            String::new(),
            CancelToken::new(),
            0.0,
        )
        .unwrap_or_else(|e| panic!("open {path} failed: {e:?}"));

        assert_eq!(track.sample_rate, expect_rate);
        assert!(
            track.duration_secs > 60.0,
            "duration={}",
            track.duration_secs
        );

        // Decode 100 packets and verify real audio signal (no NaN, non-zero energy).
        let mut max_abs = 0.0f32;
        let mut total_samples = 0usize;
        for _ in 0..100 {
            assert!(track.ensure_pcm(false, false).unwrap());
            let pcm = track.pending();
            for &s in pcm {
                assert!(s.is_finite());
                max_abs = max_abs.max(s.abs());
            }
            total_samples += pcm.len();
            let n = pcm.len();
            track.consume_pending(n);
        }
        assert!(total_samples > 100_000, "too few samples: {total_samples}");
        assert!(max_abs > 0.01, "decoded audio was silent: max={max_abs}");

        // Seek to 30s, 120s, and back to 0s and verify sub-second accuracy + decoded PCM.
        for target in [30.0, 120.0, 0.0] {
            let actual = track.seek(target).unwrap();
            assert!(
                (actual - target).abs() < 0.5,
                "seek({target}) landed at {actual}"
            );
            assert!(track.ensure_pcm(false, false).unwrap());
            assert_ne!(track.pending().len(), 0);
        }

        // Drain from near-end to EOF cleanly.
        let _ = track.seek((track.duration_secs - 3.0).max(0.0)).unwrap();
        let mut tail_packets = 0usize;
        while track.ensure_pcm(false, false).unwrap() {
            let n = track.pending().len();
            track.consume_pending(n);
            tail_packets += 1;
            assert!(tail_packets < 2000, "infinite loop near EOF");
        }
        assert!(track.decoder_eof);
    }

    #[test]
    fn decodes_and_seeks_local_webm_opus_and_mp4_aac_if_cached() {
        let Ok(home) = std::env::var("HOME") else {
            return;
        };
        let webm = format!("{home}/.cache/ogremagi.swampbox/offline/tracks/cnkST69S8VM.webm");
        let m4a = format!("{home}/.cache/ogremagi.swampbox/offline/tracks/duHs5gJfyW0.m4a");
        verify_real_file(&webm, 48_000);
        verify_real_file(&m4a, 48_000);
    }

    #[test]
    fn stereo_resampler_44100_to_48000_preserves_sine_continuity() {
        let in_rate = 44_100u32;
        let out_rate = OUTPUT_SAMPLE_RATE;
        let freq_l = 440.0_f64;
        let freq_r = 880.0_f64;
        let mut rs = StereoResampler::new(in_rate);

        // Feed 1 second of stereo sine wave in AAC-sized 1024-frame chunks.
        let total_in_frames = in_rate as usize;
        let mut all_out = Vec::new();
        let mut chunk_out = Vec::new();
        let mut produced_in = 0usize;
        while produced_in < total_in_frames {
            let n = (total_in_frames - produced_in).min(1024);
            let mut inp = Vec::with_capacity(n * 2);
            for i in 0..n {
                let t = (produced_in + i) as f64 / f64::from(in_rate);
                inp.push((2.0 * std::f64::consts::PI * freq_l * t).sin() as f32);
                inp.push((2.0 * std::f64::consts::PI * freq_r * t).sin() as f32);
            }
            rs.resample(&inp, &mut chunk_out);
            all_out.extend_from_slice(&chunk_out);
            produced_in += n;
        }

        let out_frames = all_out.len() / 2;
        assert!(
            out_frames.abs_diff(out_rate as usize) < 64,
            "expected ~{out_rate} frames, got {out_frames}"
        );
        // Check RMS error against ideal sine after initial 10-frame warmup (skipping initial 3-frame history pad).
        // The 3 zero frames at the start shift input by +3/44100s, and pos starts at 1.0 -> offset = -2/44100s.
        let time_offset = -2.0 / f64::from(in_rate);
        let mut err_sq_l = 0.0_f64;
        let mut err_sq_r = 0.0_f64;
        let mut count = 0usize;
        for f in 100..(out_frames - 100) {
            let t = f as f64 / f64::from(out_rate) + time_offset;
            let exp_l = (2.0 * std::f64::consts::PI * freq_l * t).sin();
            let exp_r = (2.0 * std::f64::consts::PI * freq_r * t).sin();
            let dl = f64::from(all_out[f * 2]) - exp_l;
            let dr = f64::from(all_out[f * 2 + 1]) - exp_r;
            err_sq_l += dl * dl;
            err_sq_r += dr * dr;
            count += 1;
        }
        let rms_l = (err_sq_l / count as f64).sqrt();
        let rms_r = (err_sq_r / count as f64).sqrt();
        assert!(rms_l < 1e-3, "left sine RMS error too high: {rms_l}");
        assert!(rms_r < 2e-3, "right sine RMS error too high: {rms_r}");
    }

    #[test]
    fn stress_test_all_cached_offline_tracks_if_present() {
        let Ok(home) = std::env::var("HOME") else {
            return;
        };
        let dir = Path::new(&home).join(".cache/ogremagi.swampbox/offline/tracks");
        let Ok(entries) = std::fs::read_dir(&dir) else {
            return;
        };
        let mut files: Vec<_> = entries
            .filter_map(|e| e.ok().map(|e| e.path()))
            .filter(|p| {
                p.is_file()
                    && matches!(
                        p.extension().and_then(|e| e.to_str()),
                        Some("webm" | "m4a" | "mp4")
                    )
            })
            .collect();
        files.sort();
        if files.is_empty() {
            return;
        }

        // Load index.json durations if present to cross-check container durations.
        let index_path = Path::new(&home).join(".cache/ogremagi.swampbox/offline/index.json");
        let mut expected_durs: std::collections::HashMap<String, f64> =
            std::collections::HashMap::new();
        if let Ok(raw) = std::fs::read_to_string(&index_path)
            && let Ok(val) = serde_json::from_str::<serde_json::Value>(&raw)
            && let Some(tracks) = val.get("tracks").and_then(|v| v.as_object())
        {
            for (vid, entry) in tracks {
                if let Some(d) = entry.get("duration").and_then(serde_json::Value::as_f64)
                    && d > 0.0
                {
                    expected_durs.insert(vid.clone(), d);
                }
            }
        }

        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let client = HttpClient::new();
        let mut failures = Vec::new();
        for path in &files {
            let name = path.file_name().unwrap().to_string_lossy().to_string();
            let vid = path
                .file_stem()
                .map_or_default(|s| s.to_string_lossy().to_string());
            let res = ActiveTrack::open(
                &client,
                rt.handle(),
                format!("file://{}", path.display()),
                String::new(),
                CancelToken::new(),
                0.0,
            );
            let mut track = match res {
                Ok(t) => t,
                Err(e) => {
                    failures.push(format!("{name}: open failed: {e:?}"));
                    continue;
                }
            };
            if track.sample_rate != OUTPUT_SAMPLE_RATE {
                failures.push(format!(
                    "{name}: expected 48kHz output, got {}",
                    track.sample_rate
                ));
                continue;
            }
            if track.duration_secs <= 1.0 || !track.duration_secs.is_finite() {
                failures.push(format!("{name}: bad duration {}", track.duration_secs));
                continue;
            }
            if let Some(&exp) = expected_durs.get(&vid)
                && (track.duration_secs - exp).abs() > 3.0
            {
                failures.push(format!(
                    "{name}: duration {:.2}s differs from index.json {:.2}s",
                    track.duration_secs, exp
                ));
            }

            // Decode 10 packets from start
            let mut got_pcm = false;
            for _ in 0..10 {
                match track.ensure_pcm(false, false) {
                    Ok(true) => {
                        let pcm = track.pending();
                        if pcm.iter().any(|s| !s.is_finite()) {
                            failures.push(format!("{name}: non-finite PCM at start"));
                            break;
                        }
                        got_pcm = true;
                        let n = pcm.len();
                        track.consume_pending(n);
                    }
                    Ok(false) => break,
                    Err(e) => {
                        failures.push(format!("{name}: decode error at start: {e:?}"));
                        break;
                    }
                }
            }
            if !got_pcm {
                failures.push(format!("{name}: produced no PCM at start"));
                continue;
            }

            // Seek 50%, 90%, and 0%
            for frac in [0.5, 0.9, 0.0] {
                let target = track.duration_secs * frac;
                match track.seek(target) {
                    Ok(actual) => {
                        if (actual - target).abs() > 2.0 {
                            failures
                                .push(format!("{name}: seek({target:.2}) landed at {actual:.2}"));
                        }
                        if !matches!(track.ensure_pcm(false, false), Ok(true)) {
                            failures.push(format!("{name}: no PCM after seek({target:.2})"));
                        }
                    }
                    Err(e) => failures.push(format!("{name}: seek({target:.2}) failed: {e:?}")),
                }
            }

            // Seek near end (duration - 2s) and drain to EOF
            let tail_start = (track.duration_secs - 2.0).max(0.0);
            if let Err(e) = track.seek(tail_start) {
                failures.push(format!("{name}: tail seek failed: {e:?}"));
                continue;
            }
            let mut pkts = 0usize;
            loop {
                match track.ensure_pcm(false, false) {
                    Ok(true) => {
                        let n = track.pending().len();
                        track.consume_pending(n);
                        pkts += 1;
                        if pkts > 4000 {
                            failures.push(format!("{name}: infinite loop draining tail"));
                            break;
                        }
                    }
                    Ok(false) => break,
                    Err(e) => {
                        failures.push(format!("{name}: tail decode error: {e:?}"));
                        break;
                    }
                }
            }
        }
        assert!(
            failures.is_empty(),
            "stress test failed on {}/{} cached tracks:\n{}",
            failures.len(),
            files.len(),
            failures.join("\n")
        );
    }
}
