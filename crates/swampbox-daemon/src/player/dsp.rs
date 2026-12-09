use swampbox_core::model::EqConfig;

const EQ_FREQS: [f64; 10] = [
    32.0, 64.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0,
];

#[derive(Debug, Clone, Copy)]
pub(crate) struct BiquadCoeffs {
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
pub(crate) struct DspParams {
    pub(crate) eq_enabled: bool,
    pub(crate) preamp_gain: f32,
    pub(crate) bands: [BiquadCoeffs; 10],
    pub(crate) band_active: [bool; 10],
    pub(crate) loudness: bool,
    pub(crate) target_gain: f32,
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
pub(crate) fn loudness_norm_gain(loudness_db: Option<f64>, enabled: bool) -> f32 {
    if !enabled {
        return 1.0;
    }
    match loudness_db {
        Some(db) if db.is_finite() && db > 0.0 => 10.0_f64.powf(-db.min(24.0) / 20.0) as f32,
        _ => 1.0,
    }
}

impl DspParams {
    pub(crate) fn build(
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

pub(crate) struct RtDsp {
    pub(crate) params: DspParams,
    pub(crate) seen_version: u64,
    states: [BiquadState; 10],
    cur_gain: f32,
    rms_sq: f32,
    loudness_gain: f32,
}

impl RtDsp {
    pub(crate) fn new(params: DspParams, version: u64) -> Self {
        Self {
            cur_gain: params.target_gain,
            params,
            seen_version: version,
            states: [BiquadState::default(); 10],
            rms_sq: 0.04,
            loudness_gain: 1.0,
        }
    }

    pub(crate) fn process_interleaved(&mut self, buf: &mut [f32]) {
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

    #[inline]
    pub(crate) fn cur_gain(&self) -> f32 {
        self.cur_gain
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

/// Linear amplitude threshold for silence trimming (~`-50 dBFS`).
pub(crate) const SILENCE_THRESHOLD: f32 = 0.003_162_3;

/// Equal-power crossfade gains `(outgoing_gain, incoming_gain)` for normalized progress `t in [0, 1]`.
#[inline]
pub(crate) fn equal_power_gains(progress: f32) -> (f32, f32) {
    let t = progress.clamp(0.0, 1.0);
    let angle = t * std::f32::consts::FRAC_PI_2;
    (angle.cos(), angle.sin())
}

/// Return the frame index of the first stereo frame exceeding `threshold`, or `None` if all silent.
pub(crate) fn find_first_non_silent_frame(interleaved: &[f32], threshold: f32) -> Option<usize> {
    interleaved
        .as_chunks::<2>()
        .0
        .iter()
        .position(|lr| lr[0].abs().max(lr[1].abs()) >= threshold)
}

/// Apply a short linear fade-in over `[0, total_fade_frames)` to avoid clicks after trimming.
pub(crate) fn apply_fade_in(interleaved: &mut [f32], fade_offset: usize, total_fade_frames: usize) {
    if total_fade_frames == 0 || fade_offset >= total_fade_frames {
        return;
    }
    let denom = total_fade_frames as f32;
    for (idx, lr) in interleaved.as_chunks_mut::<2>().0.iter_mut().enumerate() {
        let frame = fade_offset + idx;
        if frame >= total_fade_frames {
            break;
        }
        let g = (frame as f32) / denom;
        lr[0] *= g;
        lr[1] *= g;
    }
}

/// Update the running count of consecutive silent stereo frames across `interleaved`.
pub(crate) fn update_trailing_silence(
    interleaved: &[f32],
    threshold: f32,
    mut consecutive_silent: u64,
) -> u64 {
    for lr in interleaved.as_chunks::<2>().0 {
        if lr[0].abs().max(lr[1].abs()) < threshold {
            consecutive_silent = consecutive_silent.saturating_add(1);
        } else {
            consecutive_silent = 0;
        }
    }
    consecutive_silent
}

/// Mix `n_frames` of outgoing + incoming stereo PCM into `dest` using an equal-power curve.
/// `out_pcm` may be shorter than `in_pcm` (e.g. if the outgoing track ended early); missing
/// outgoing samples are treated as silence (`0.0`).
pub(crate) fn mix_crossfade_frames(
    out_pcm: &[f32],
    in_pcm: &[f32],
    dest: &mut Vec<f32>,
    mixed_frames: u64,
    total_frames: u64,
    out_rel_gain: f32,
) -> usize {
    let n_frames = in_pcm.len() / 2;
    dest.clear();
    dest.reserve(n_frames * 2);
    let denom = total_frames.max(1) as f32;
    let out_frames = out_pcm.len() / 2;

    for i in 0..n_frames {
        let progress = ((mixed_frames + i as u64) as f32) / denom;
        let (g_out, g_in) = equal_power_gains(progress);
        let (ol, or) = if i < out_frames {
            (out_pcm[i * 2], out_pcm[i * 2 + 1])
        } else {
            (0.0, 0.0)
        };
        let il = in_pcm[i * 2];
        let ir = in_pcm[i * 2 + 1];
        let ml = (ol * g_out * out_rel_gain + il * g_in).clamp(-1.0, 1.0);
        let mr = (or * g_out * out_rel_gain + ir * g_in).clamp(-1.0, 1.0);
        dest.push(ml);
        dest.push(mr);
    }
    n_frames
}

#[cfg(test)]
mod tests {
    use super::*;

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
    fn equal_power_crossfade_preserves_energy_and_endpoints() {
        let (o0, i0) = equal_power_gains(0.0);
        assert!((o0 - 1.0).abs() < 1e-6 && i0.abs() < 1e-6);

        let (om, im) = equal_power_gains(0.5);
        assert!((om * om + im * im - 1.0).abs() < 1e-5);

        let (o1, i1) = equal_power_gains(1.0);
        assert!(o1.abs() < 1e-5 && (i1 - 1.0).abs() < 1e-6);

        let out_pcm = vec![0.5f32; 8];
        let in_pcm = vec![0.25f32; 8];
        let mut mixed = Vec::new();
        let n = mix_crossfade_frames(&out_pcm, &in_pcm, &mut mixed, 0, 4, 1.0);
        assert_eq!(n, 4);
        assert_eq!(mixed.len(), 8);
        // Frame 0 is 100% outgoing (0.5)
        assert!((mixed[0] - 0.5).abs() < 1e-5);
        assert!(mixed.iter().all(|s| s.is_finite() && s.abs() <= 1.0));
    }

    #[test]
    fn silence_detection_and_fade_in_behave_accurately() {
        let mut pcm = vec![0.0, 0.0, 0.001, -0.002, 0.2, -0.1, 0.0, 0.0];
        assert_eq!(
            find_first_non_silent_frame(&pcm, SILENCE_THRESHOLD),
            Some(2)
        );

        let silent_only = vec![0.0005f32; 10];
        assert_eq!(
            find_first_non_silent_frame(&silent_only, SILENCE_THRESHOLD),
            None
        );
        assert_eq!(
            update_trailing_silence(&silent_only, SILENCE_THRESHOLD, 3),
            8
        );
        assert_eq!(update_trailing_silence(&pcm, SILENCE_THRESHOLD, 10), 1);

        apply_fade_in(&mut pcm[4..], 0, 2);
        assert!(pcm[4].abs() < 1e-6 && pcm[5].abs() < 1e-6);
    }
}
