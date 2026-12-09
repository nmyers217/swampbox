#![allow(unsafe_code)]

use std::ffi::{c_float, c_int, c_uchar};
use std::fs::File;
use std::io;
use std::path::Path;

use log::debug;
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use symphonia::core::audio::SampleBuffer;
use symphonia::core::codecs::{CODEC_TYPE_NULL, CODEC_TYPE_OPUS, Decoder, DecoderOptions};
use symphonia::core::errors::Error as SymphError;
use symphonia::core::formats::{FormatOptions, FormatReader, SeekMode, SeekTo};
use symphonia::core::io::{MediaSourceStream, MediaSourceStreamOptions};
use symphonia::core::meta::MetadataOptions;
use symphonia::core::probe::Hint;
use symphonia::core::units::{Time, TimeBase};
use tokio::runtime::Handle as TokioHandle;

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

struct OpusDec(*mut OpusDecoderRaw);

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
        Ok(Self(raw))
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
                self.0,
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
        out.truncate(frames as usize * 2);
        Ok(frames > 0)
    }
}

impl Drop for OpusDec {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe { opus_decoder_destroy(self.0) };
        }
    }
}

fn symph_to_track_err(ctx: &str, e: &SymphError) -> TrackErr {
    match e {
        SymphError::IoError(io_e) => TrackErr::from_io(ctx, io_e),
        _ => TrackErr::failed(format!("{ctx}: {e}")),
    }
}

enum TrackDecoder {
    Opus(OpusDec),
    Symphonia {
        decoder: Box<dyn Decoder>,
        sample_buf: Option<SampleBuffer<f32>>,
    },
}

pub(crate) struct ActiveTrack {
    format: Box<dyn FormatReader>,
    track_id: u32,
    time_base: Option<TimeBase>,
    decoder: TrackDecoder,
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
        let (mss, hint) = if let Some(local_path) = url.strip_prefix("file://") {
            let path = Path::new(local_path);
            let file = File::open(path)
                .map_err(|e| TrackErr::failed(format!("open offline file: {e}")))?;
            let mut h = Hint::new();
            if let Some(ext) = path.extension().and_then(|s| s.to_str()) {
                h.with_extension(ext);
            }
            (
                MediaSourceStream::new(Box::new(file), MediaSourceStreamOptions::default()),
                h,
            )
        } else {
            let src = HttpRangeSource::open(client.clone(), rt.clone(), url, user_agent, cancel)?;
            (
                MediaSourceStream::new(Box::new(src), MediaSourceStreamOptions::default()),
                Hint::new(),
            )
        };

        let probed = symphonia::default::get_probe()
            .format(
                &hint,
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
            .ok_or_else(|| TrackErr::failed("no audio track in stream"))?;

        let track_id = track.id;
        let params = track.codec_params.clone();
        let is_opus = params.codec == CODEC_TYPE_OPUS;
        let sample_rate = if is_opus {
            48_000
        } else {
            params.sample_rate.unwrap_or(44_100).max(1)
        };
        let time_base = params.time_base;
        let duration_secs = params
            .n_frames
            .and_then(|frames| time_base.map(|tb| tb.calc_time(frames)))
            .map_or(0.0, |t| t.seconds as f64 + t.frac);

        let decoder = if is_opus {
            TrackDecoder::Opus(OpusDec::new().map_err(TrackErr::Failed)?)
        } else {
            let dec = symphonia::default::get_codecs()
                .make(&params, &DecoderOptions::default())
                .map_err(|e| TrackErr::failed(format!("codec init failed: {e}")))?;
            TrackDecoder::Symphonia {
                decoder: dec,
                sample_buf: None,
            }
        };

        let mut active = Self {
            format,
            track_id,
            time_base,
            decoder,
            sample_rate,
            duration_secs,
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
        let seeked = self
            .format
            .seek(
                SeekMode::Accurate,
                SeekTo::Time {
                    time: Time::new(clamped.trunc() as u64, clamped.fract()),
                    track_id: Some(self.track_id),
                },
            )
            .map_err(|e| symph_to_track_err("seek failed", &e))?;

        if let TrackDecoder::Symphonia { decoder, .. } = &mut self.decoder {
            decoder.reset();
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

        let actual = self.time_base.map_or(clamped, |tb| {
            let t = tb.calc_time(seeked.actual_ts);
            t.seconds as f64 + t.frac
        });
        self.seek_base_secs = actual;
        Ok(actual)
    }

    pub(crate) fn decoded_position_secs(&self) -> f64 {
        self.seek_base_secs + (self.decoded_frames as f64 / f64::from(self.sample_rate))
    }

    /// Ensure `self.pending()` is non-empty, decoding and applying optional silence trimming
    /// until PCM is ready or EOF/cancellation is reached. Returns `Ok(true)` if PCM is available.
    pub(crate) fn ensure_pcm(&mut self, trim_silence: bool) -> std::result::Result<bool, TrackErr> {
        while self.pending_offset >= self.pending_pcm.len() {
            if self.decoder_eof || !self.decode_next_packet()? {
                return Ok(false);
            }
            self.apply_silence_trim(trim_silence);
        }
        Ok(true)
    }

    fn apply_silence_trim(&mut self, trim_enabled: bool) {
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

        if self.leading_trimmed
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
                Err(e) => return Err(symph_to_track_err("demux error", &e)),
            };

            if packet.track_id() != self.track_id {
                continue;
            }

            match &mut self.decoder {
                TrackDecoder::Opus(dec) => {
                    if dec
                        .decode(packet.buf(), &mut self.pending_pcm)
                        .map_err(TrackErr::Failed)?
                    {
                        self.pending_offset = 0;
                        return Ok(true);
                    }
                }
                TrackDecoder::Symphonia {
                    decoder,
                    sample_buf,
                } => {
                    let decoded = match decoder.decode(&packet) {
                        Ok(d) => d,
                        Err(SymphError::DecodeError(msg)) => {
                            debug!("skipping corrupt audio frame: {msg}");
                            continue;
                        }
                        Err(e) => return Err(TrackErr::failed(format!("decode error: {e}"))),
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

                    self.pending_pcm.clear();
                    if channels == 2 {
                        self.pending_pcm.extend_from_slice(raw);
                    } else if channels == 1 {
                        self.pending_pcm.reserve(raw.len() * 2);
                        for &s in raw {
                            self.pending_pcm.push(s);
                            self.pending_pcm.push(s);
                        }
                    } else {
                        for frame in raw.chunks_exact(channels) {
                            self.pending_pcm.push(frame[0]);
                            self.pending_pcm.push(frame[1]);
                        }
                    }
                    self.pending_offset = 0;
                    return Ok(true);
                }
            }
        }
    }
}
