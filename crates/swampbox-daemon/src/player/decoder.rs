#![allow(unsafe_code)]

use std::ffi::{c_float, c_int, c_uchar};
use std::fs::File;
use std::io;
use std::path::Path;
use std::sync::Arc;
use std::sync::atomic::AtomicBool;

use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use symphonia::core::audio::SampleBuffer;
use symphonia::core::codecs::{CODEC_TYPE_NULL, CODEC_TYPE_OPUS, Decoder, DecoderOptions};
use symphonia::core::errors::Error as SymphError;
use symphonia::core::formats::{FormatOptions, FormatReader, SeekMode, SeekTo};
use symphonia::core::io::{MediaSourceStream, MediaSourceStreamOptions};
use symphonia::core::meta::MetadataOptions;
use symphonia::core::probe::Hint;
use symphonia::core::units::Time;
use tokio::runtime::Handle as TokioHandle;
use tokio::sync::Notify;
use tracing::debug;

use super::dsp::{
    SILENCE_THRESHOLD, apply_fade_in, find_first_non_silent_frame, update_trailing_silence,
};
use super::http_source::{HttpRangeSource, TrackErr};

/// Maximum Opus frame size (120 ms @ 48 kHz).
const OPUS_MAX_FRAME_SAMPLES: usize = 5760;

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

pub(crate) struct ActiveTrack {
    format: Box<dyn FormatReader>,
    track_id: u32,
    decoder: TrackDecoder,
    pub(crate) sample_rate: u32,
    pub(crate) duration_secs: f64,
    pub(crate) seek_base_secs: f64,
    pub(crate) decoded_frames: u64,
    pub(crate) leading_trimmed: bool,
    pub(crate) leading_skipped_frames: u64,
    pub(crate) fade_in_offset: usize,
    pub(crate) fade_in_total: usize,
    pub(crate) trailing_silent_frames: u64,
    pub(crate) decoder_eof: bool,
    pub(crate) ended_emitted: bool,
    pub(crate) pending_pcm: Vec<f32>,
    pub(crate) pending_offset: usize,
}

impl ActiveTrack {
    pub(crate) fn open(
        client: &reqwest::Client,
        rt: &TokioHandle,
        url: String,
        user_agent: String,
        cancel: Arc<AtomicBool>,
        cancel_notify: Arc<Notify>,
        seek_secs: f64,
    ) -> std::result::Result<Self, TrackErr> {
        let (mss, hint) = if let Some(local_path) = url.strip_prefix("file://") {
            let path = Path::new(local_path);
            let file = File::open(path).map_err(|e| {
                TrackErr::Failed(SwampboxError::new(
                    ErrorCode::AudioFailed,
                    format!("open offline file: {e}"),
                ))
            })?;
            let mut h = Hint::new();
            if let Some(ext) = path.extension().and_then(|s| s.to_str()) {
                h.with_extension(ext);
            }
            (
                MediaSourceStream::new(Box::new(file), MediaSourceStreamOptions::default()),
                h,
            )
        } else {
            let src = HttpRangeSource::open(
                client.clone(),
                rt.clone(),
                url,
                user_agent,
                cancel,
                cancel_notify,
            )?;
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

    pub(crate) fn seek(&mut self, secs: f64) -> std::result::Result<f64, TrackErr> {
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
        self.decoded_frames = 0;
        self.leading_trimmed = true;
        self.leading_skipped_frames = 0;
        self.fade_in_offset = 0;
        self.fade_in_total = 0;
        self.trailing_silent_frames = 0;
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

    pub(crate) fn decoded_position_secs(&self) -> f64 {
        self.seek_base_secs + (self.decoded_frames as f64 / f64::from(self.sample_rate.max(1)))
    }

    pub(crate) fn apply_silence_trim(&mut self, trim_enabled: bool) {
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
            match find_first_non_silent_frame(
                &self.pending_pcm[self.pending_offset..],
                SILENCE_THRESHOLD,
            ) {
                None => {
                    let pkt_frames = ((self.pending_pcm.len() - self.pending_offset) / 2) as u64;
                    if self.leading_skipped_frames.saturating_add(pkt_frames) <= max_skip {
                        self.leading_skipped_frames =
                            self.leading_skipped_frames.saturating_add(pkt_frames);
                        self.pending_offset = self.pending_pcm.len();
                        return;
                    }
                    self.leading_trimmed = true;
                    if self.leading_skipped_frames > 0 {
                        self.seek_base_secs +=
                            self.leading_skipped_frames as f64 / f64::from(self.sample_rate.max(1));
                    }
                }
                Some(first_frame) => {
                    self.leading_skipped_frames = self
                        .leading_skipped_frames
                        .saturating_add(first_frame as u64);
                    self.pending_offset += first_frame * 2;
                    self.leading_trimmed = true;
                    if self.leading_skipped_frames > 0 {
                        self.seek_base_secs +=
                            self.leading_skipped_frames as f64 / f64::from(self.sample_rate.max(1));
                        self.fade_in_total = (self.sample_rate as usize / 200).max(1);
                        self.fade_in_offset = 0;
                    }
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
                    &self.pending_pcm[self.pending_offset..],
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

    /// Decode the next audio packet into `self.pending_pcm`. Returns `Ok(false)` on EOF.
    pub(crate) fn decode_next_packet(&mut self) -> std::result::Result<bool, TrackErr> {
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
