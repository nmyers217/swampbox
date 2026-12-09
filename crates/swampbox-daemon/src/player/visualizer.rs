use std::f32::consts::PI;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use serde::Serialize;

use super::ring::MonoSpscRing;

/// Number of mono PCM samples per FFT window (~21.3 ms @ 48 kHz).
pub const FFT_SIZE: usize = 1024;
/// Number of logarithmically spaced spectrum bars emitted to the UI.
pub const SPECTRUM_BARS: usize = 24;
/// Number of waveform envelope points emitted to the UI.
pub const WAVE_POINTS: usize = 32;

/// Lock-free bridge between the PipeWire RT audio callback and the async visualizer analyzer.
pub struct VisualizerTap {
    enabled: AtomicBool,
    sample_rate: AtomicU32,
    ring: MonoSpscRing,
}

impl std::fmt::Debug for VisualizerTap {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("VisualizerTap")
            .field("enabled", &self.enabled.load(Ordering::Relaxed))
            .field("sample_rate", &self.sample_rate.load(Ordering::Relaxed))
            .finish_non_exhaustive()
    }
}

impl Default for VisualizerTap {
    fn default() -> Self {
        Self::new()
    }
}

impl VisualizerTap {
    pub fn new() -> Self {
        Self {
            enabled: AtomicBool::new(false),
            sample_rate: AtomicU32::new(48_000),
            ring: MonoSpscRing::new(),
        }
    }

    pub fn set_enabled(&self, enabled: bool) {
        let prev = self.enabled.swap(enabled, Ordering::Release);
        if !enabled && prev {
            self.ring.drain_all();
        }
    }

    #[inline]
    pub fn is_enabled(&self) -> bool {
        self.enabled.load(Ordering::Relaxed)
    }

    pub fn set_sample_rate(&self, sample_rate: u32) {
        self.sample_rate
            .store(sample_rate.max(8_000), Ordering::Relaxed);
    }

    pub fn sample_rate(&self) -> u32 {
        self.sample_rate.load(Ordering::Relaxed)
    }

    /// Called from the PipeWire real-time audio thread.
    /// Strictly lock-free, allocation-free, and a single atomic load when disabled.
    #[inline]
    pub fn push_stereo(&self, interleaved: &[f32], cur_gain: f32) {
        if !self.enabled.load(Ordering::Relaxed) || interleaved.is_empty() {
            return;
        }
        // Compensate for user volume attenuation so the visualizer stays lively at low volumes,
        // while dropping cleanly to 0 when muted or at 0% volume.
        let scale = if cur_gain > 0.008 {
            (1.0 / cur_gain).min(16.0)
        } else {
            0.0
        };
        self.ring.push_stereo_mono(interleaved, scale);
    }

    pub fn pop_mono(&self, dst: &mut [f32]) -> usize {
        self.ring.pop(dst)
    }
}

/// Compact visualizer snapshot serialized over Unix socket IPC (~200 bytes JSON).
#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
pub struct VisualizerFrame {
    pub bars: [u8; SPECTRUM_BARS],
    pub wave: [u8; WAVE_POINTS],
}

impl VisualizerFrame {
    pub const ZERO: Self = Self {
        bars: [0; SPECTRUM_BARS],
        wave: [0; WAVE_POINTS],
    };

    pub fn is_silent(&self) -> bool {
        self.bars.iter().all(|&b| b == 0) && self.wave.iter().all(|&w| w == 0)
    }
}

/// Stateful FFT spectrum + waveform envelope analyzer.
/// Zero heap allocations after construction.
pub struct VisualizerAnalyzer {
    history: [f32; FFT_SIZE],
    window: [f32; FFT_SIZE],
    fft_re: [f32; FFT_SIZE],
    fft_im: [f32; FFT_SIZE],
    smooth_bars: [f32; SPECTRUM_BARS],
    smooth_wave: [f32; WAVE_POINTS],
    drain_buf: [f32; 2048],
}

impl std::fmt::Debug for VisualizerAnalyzer {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("VisualizerAnalyzer").finish_non_exhaustive()
    }
}

impl Default for VisualizerAnalyzer {
    fn default() -> Self {
        Self::new()
    }
}

impl VisualizerAnalyzer {
    pub fn new() -> Self {
        let mut window = [0.0f32; FFT_SIZE];
        let denom = (FFT_SIZE - 1) as f32;
        for (i, w) in window.iter_mut().enumerate() {
            *w = 0.5 * (1.0 - (2.0 * PI * (i as f32) / denom).cos());
        }
        Self {
            history: [0.0; FFT_SIZE],
            window,
            fft_re: [0.0; FFT_SIZE],
            fft_im: [0.0; FFT_SIZE],
            smooth_bars: [0.0; SPECTRUM_BARS],
            smooth_wave: [0.0; WAVE_POINTS],
            drain_buf: [0.0; 2048],
        }
    }

    /// Pull any newly played samples from `tap`, update the sliding window, and compute a frame.
    /// If no new audio arrived (e.g. paused), smoothly decays the bars and waveform toward zero.
    pub fn tick(&mut self, tap: &VisualizerTap) -> VisualizerFrame {
        let mut total_read = 0usize;
        loop {
            let n = tap.pop_mono(&mut self.drain_buf);
            if n == 0 {
                break;
            }
            total_read += n;
            push_history(&mut self.history, &self.drain_buf[..n]);
            if n < self.drain_buf.len() {
                break;
            }
        }

        if total_read == 0 {
            return self.decay_frame();
        }

        self.analyze_window(tap.sample_rate())
    }

    /// Directly feed mono samples (useful for unit tests).
    #[cfg(test)]
    pub fn feed_samples(&mut self, samples: &[f32], sample_rate: u32) -> VisualizerFrame {
        push_history(&mut self.history, samples);
        self.analyze_window(sample_rate)
    }

    fn decay_frame(&mut self) -> VisualizerFrame {
        let mut bars = [0u8; SPECTRUM_BARS];
        for (i, s) in self.smooth_bars.iter_mut().enumerate() {
            *s *= 0.72;
            if *s < 0.01 {
                *s = 0.0;
            }
            bars[i] = (*s * 100.0).round().clamp(0.0, 100.0) as u8;
        }
        let mut wave = [0u8; WAVE_POINTS];
        for (i, s) in self.smooth_wave.iter_mut().enumerate() {
            *s *= 0.70;
            if *s < 0.01 {
                *s = 0.0;
            }
            wave[i] = (*s * 100.0).round().clamp(0.0, 100.0) as u8;
        }
        VisualizerFrame { bars, wave }
    }

    fn analyze_window(&mut self, sample_rate: u32) -> VisualizerFrame {
        // 1. Apply Hann window into FFT buffer
        for i in 0..FFT_SIZE {
            self.fft_re[i] = self.history[i] * self.window[i];
            self.fft_im[i] = 0.0;
        }

        // 2. Compute in-place radix-2 Cooley-Tukey FFT
        fft_in_place(&mut self.fft_re, &mut self.fft_im);

        // 3. Map positive-frequency FFT bins into logarithmically spaced bars
        let sr = (sample_rate.max(8_000)) as f32;
        let nyquist = sr * 0.5;
        let f_min = 45.0f32;
        let f_max = 16_000.0f32.min(nyquist * 0.92).max(f_min * 2.0);
        let log_ratio = (f_max / f_min).ln();
        let half = FFT_SIZE / 2;
        // Compensate for Hann window coherent gain (0.5) and FFT_SIZE/2 normalization.
        let norm = 4.0 / (FFT_SIZE as f32);

        let mut raw_bars = [0.0f32; SPECTRUM_BARS];
        for (b, slot) in raw_bars.iter_mut().enumerate() {
            let t0 = (b as f32) / (SPECTRUM_BARS as f32);
            let t1 = ((b + 1) as f32) / (SPECTRUM_BARS as f32);
            let f0 = f_min * (log_ratio * t0).exp();
            let f1 = f_min * (log_ratio * t1).exp();

            let mut bin0 = ((f0 * (FFT_SIZE as f32)) / sr).floor() as usize;
            let mut bin1 = ((f1 * (FFT_SIZE as f32)) / sr).ceil() as usize;
            bin0 = bin0.clamp(1, half - 1);
            bin1 = bin1.clamp(bin0 + 1, half);

            // RMS magnitude across bins in this band
            let mut sum_sq = 0.0f32;
            let count = (bin1 - bin0) as f32;
            for k in bin0..bin1 {
                let re = self.fft_re[k];
                let im = self.fft_im[k];
                sum_sq += re * re + im * im;
            }
            let mag = (sum_sq / count).sqrt() * norm;

            // Convert to dBFS with gentle visual treble tilt (+6 dB across full range)
            let db = if mag > 1e-6 {
                20.0 * mag.log10() + 6.0 * t0
            } else {
                -100.0
            };
            // Map [-52 dB .. -4 dB] -> [0.0 .. 1.0]
            let level = ((db + 52.0) / 48.0).clamp(0.0, 1.0);
            *slot = level;
        }

        // Smooth attack / release ballistics
        let mut bars = [0u8; SPECTRUM_BARS];
        for (i, &target) in raw_bars.iter().enumerate() {
            let cur = self.smooth_bars[i];
            let alpha = if target > cur { 0.68 } else { 0.24 };
            let next = cur + (target - cur) * alpha;
            self.smooth_bars[i] = if next < 0.008 { 0.0 } else { next };
            bars[i] = (self.smooth_bars[i] * 100.0).round().clamp(0.0, 100.0) as u8;
        }

        // 4. Compute 32-point waveform envelope from the sliding window
        let chunk_len = FFT_SIZE / WAVE_POINTS; // 32 samples per point
        let mut wave = [0u8; WAVE_POINTS];
        for (i, slot) in wave.iter_mut().enumerate() {
            let start = i * chunk_len;
            let slice = &self.history[start..start + chunk_len];
            let mut peak = 0.0f32;
            let mut sum_sq = 0.0f32;
            for &s in slice {
                let a = s.abs();
                if a > peak {
                    peak = a;
                }
                sum_sq += s * s;
            }
            let rms = (sum_sq / (chunk_len as f32)).sqrt();
            // Blend RMS and peak with soft perceptual curve so quiet passages still breathe
            let amp = (0.55 * peak + 0.45 * rms).clamp(0.0, 1.0).powf(0.65);
            let cur = self.smooth_wave[i];
            let alpha = if amp > cur { 0.72 } else { 0.28 };
            let next = cur + (amp - cur) * alpha;
            self.smooth_wave[i] = if next < 0.008 { 0.0 } else { next };
            *slot = (self.smooth_wave[i] * 100.0).round().clamp(0.0, 100.0) as u8;
        }

        VisualizerFrame { bars, wave }
    }
}

fn push_history(history: &mut [f32; FFT_SIZE], samples: &[f32]) {
    if samples.len() >= FFT_SIZE {
        let tail = &samples[samples.len() - FFT_SIZE..];
        history.copy_from_slice(tail);
    } else if !samples.is_empty() {
        let shift = samples.len();
        history.copy_within(shift..FFT_SIZE, 0);
        history[FFT_SIZE - shift..].copy_from_slice(samples);
    }
}

/// Iterative in-place radix-2 Cooley-Tukey FFT (`n` must be a power of two).
fn fft_in_place(re: &mut [f32], im: &mut [f32]) {
    let n = re.len();
    debug_assert_eq!(n, im.len());
    debug_assert!(n.is_power_of_two());

    // Bit-reversal permutation
    let mut j = 0usize;
    for i in 1..n {
        let mut bit = n >> 1;
        while j & bit != 0 {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if i < j {
            re.swap(i, j);
            im.swap(i, j);
        }
    }

    // Cooley-Tukey butterfly stages
    let mut len = 2usize;
    while len <= n {
        let half = len >> 1;
        let angle = -2.0 * PI / (len as f32);
        let w_step_re = angle.cos();
        let w_step_im = angle.sin();

        let mut i = 0usize;
        while i < n {
            let mut w_re = 1.0f32;
            let mut w_im = 0.0f32;
            for k in 0..half {
                let u_re = re[i + k];
                let u_im = im[i + k];
                let v_re = re[i + k + half] * w_re - im[i + k + half] * w_im;
                let v_im = re[i + k + half] * w_im + im[i + k + half] * w_re;

                re[i + k] = u_re + v_re;
                im[i + k] = u_im + v_im;
                re[i + k + half] = u_re - v_re;
                im[i + k + half] = u_im - v_im;

                let next_w_re = w_re * w_step_re - w_im * w_step_im;
                let next_w_im = w_re * w_step_im + w_im * w_step_re;
                w_re = next_w_re;
                w_im = next_w_im;
            }
            i += len;
        }
        len <<= 1;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sine_wave(freq_hz: f32, sample_rate: u32, len: usize, amp: f32) -> Vec<f32> {
        (0..len)
            .map(|i| amp * (2.0 * PI * freq_hz * (i as f32) / (sample_rate as f32)).sin())
            .collect()
    }

    #[test]
    fn fft_detects_low_and_mid_frequencies_in_distinct_bars() {
        let mut bass_analyzer = VisualizerAnalyzer::new();
        let bass = sine_wave(90.0, 48_000, FFT_SIZE, 0.5);
        let bass_frame = bass_analyzer.feed_samples(&bass, 48_000);
        let bass_peak_idx = bass_frame
            .bars
            .iter()
            .enumerate()
            .max_by_key(|(_, v)| **v)
            .map(|(i, _)| i)
            .unwrap();
        assert!(
            bass_peak_idx <= 4,
            "90 Hz should peak in low bars, got idx {bass_peak_idx}: {:?}",
            bass_frame.bars
        );
        assert!(bass_frame.bars[bass_peak_idx] > 40);
        assert!(bass_frame.bars[SPECTRUM_BARS - 1] < 10);

        let mut mid_analyzer = VisualizerAnalyzer::new();
        let mid = sine_wave(2_000.0, 48_000, FFT_SIZE, 0.5);
        let mid_frame = mid_analyzer.feed_samples(&mid, 48_000);
        let mid_peak_idx = mid_frame
            .bars
            .iter()
            .enumerate()
            .max_by_key(|(_, v)| **v)
            .map(|(i, _)| i)
            .unwrap();
        assert!(
            (12..=17).contains(&mid_peak_idx),
            "2 kHz should peak in upper-mid bars, got idx {mid_peak_idx}: {:?}",
            mid_frame.bars
        );
        assert!(mid_frame.bars[mid_peak_idx] > 40);
        assert!(mid_frame.bars[0] < 10);
        assert!(mid_frame.wave.iter().all(|&w| w > 25));
    }

    #[test]
    fn silence_decays_to_zero_and_tap_gates_on_enabled() {
        let tap = VisualizerTap::new();
        let stereo = vec![0.4f32; 512];

        // Disabled tap ignores pushed samples
        tap.push_stereo(&stereo, 1.0);
        let mut out = vec![0.0f32; 256];
        assert_eq!(tap.pop_mono(&mut out), 0);

        // Enabled tap compensates for low volume gain
        tap.set_enabled(true);
        tap.push_stereo(&[0.05, 0.05, -0.05, -0.05], 0.1);
        assert_eq!(tap.pop_mono(&mut out), 2);
        assert!((out[0] - 0.5).abs() < 1e-5);
        assert!((out[1] + 0.5).abs() < 1e-5);

        // Muted (cur_gain == 0) writes zeros
        tap.push_stereo(&[0.5, 0.5], 0.0);
        assert_eq!(tap.pop_mono(&mut out), 1);
        assert!(out[0].abs() < 1e-6);

        // Analyzer decays cleanly to silence
        let mut analyzer = VisualizerAnalyzer::new();
        let tone = sine_wave(440.0, 48_000, FFT_SIZE, 0.5);
        let active = analyzer.feed_samples(&tone, 48_000);
        assert!(!active.is_silent());

        let mut frame = active;
        for _ in 0..25 {
            frame = analyzer.tick(&tap);
        }
        assert!(
            frame.is_silent(),
            "expected decay to silence, got {frame:?}"
        );
    }
}
