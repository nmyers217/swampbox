#![allow(unsafe_code)]

use std::cell::UnsafeCell;
use std::sync::atomic::{AtomicUsize, Ordering};

/// Power-of-two ring capacity in f32 samples (32,768 stereo frames ≈ 682 ms @ 48 kHz = 256 KB).
const RING_CAP: usize = 65_536;
const RING_MASK: usize = RING_CAP - 1;

/// Power-of-two mono ring capacity for the live visualizer tap (4,096 samples ≈ 85 ms @ 48 kHz).
const VIZ_RING_CAP: usize = 4_096;
const VIZ_RING_MASK: usize = VIZ_RING_CAP - 1;

/// Lock-free single-producer, single-consumer ring buffer for interleaved f32 PCM samples.
pub(crate) struct SpscRing {
    buf: Box<[UnsafeCell<f32>; RING_CAP]>,
    read_pos: AtomicUsize,
    write_pos: AtomicUsize,
}

unsafe impl Sync for SpscRing {}
unsafe impl Send for SpscRing {}

impl SpscRing {
    pub(crate) fn new() -> Self {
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
    pub(crate) fn available_read(&self) -> usize {
        let w = self.write_pos.load(Ordering::Acquire);
        let r = self.read_pos.load(Ordering::Relaxed);
        w.wrapping_sub(r)
    }

    #[inline]
    pub(crate) fn available_write(&self) -> usize {
        RING_CAP.saturating_sub(self.available_read())
    }

    pub(crate) fn push(&self, samples: &[f32]) -> usize {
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

    pub(crate) fn pop(&self, dst: &mut [f32]) -> usize {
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
    pub(crate) fn clear_when_stopped(&self) {
        let w = self.write_pos.load(Ordering::Relaxed);
        self.read_pos.store(w, Ordering::Release);
    }
}

/// Lock-free single-producer, single-consumer ring buffer for mono f32 visualizer samples.
/// Written from the PipeWire real-time audio callback (never blocks, drops excess on overflow)
/// and drained by the visualizer analyzer task when subscribers are active.
pub(crate) struct MonoSpscRing {
    buf: Box<[UnsafeCell<f32>; VIZ_RING_CAP]>,
    read_pos: AtomicUsize,
    write_pos: AtomicUsize,
}

unsafe impl Sync for MonoSpscRing {}
unsafe impl Send for MonoSpscRing {}

impl MonoSpscRing {
    pub(crate) fn new() -> Self {
        let vec: Vec<UnsafeCell<f32>> = (0..VIZ_RING_CAP).map(|_| UnsafeCell::new(0.0)).collect();
        let boxed: Box<[UnsafeCell<f32>; VIZ_RING_CAP]> = vec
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
    pub(crate) fn available_read(&self) -> usize {
        let w = self.write_pos.load(Ordering::Acquire);
        let r = self.read_pos.load(Ordering::Relaxed);
        w.wrapping_sub(r)
    }

    /// Push interleaved stereo PCM as mono downmix `(L + R) * 0.5 * inv_gain`.
    /// Non-blocking: writes up to available space and silently drops overflow.
    #[inline]
    pub(crate) fn push_stereo_mono(&self, interleaved: &[f32], scale: f32) {
        let frames = interleaved.len() / 2;
        if frames == 0 {
            return;
        }
        let w = self.write_pos.load(Ordering::Relaxed);
        let r = self.read_pos.load(Ordering::Acquire);
        let used = w.wrapping_sub(r);
        let avail = VIZ_RING_CAP.saturating_sub(used);
        let n = frames.min(avail);
        if n == 0 {
            return;
        }
        // If fewer slots are free than incoming frames, take the most recent frames.
        let start_frame = frames - n;
        for i in 0..n {
            let base = (start_frame + i) * 2;
            let mono = f32::midpoint(interleaved[base], interleaved[base + 1]) * scale;
            let idx = w.wrapping_add(i) & VIZ_RING_MASK;
            unsafe {
                *self.buf[idx].get() = mono.clamp(-1.0, 1.0);
            }
        }
        self.write_pos.store(w.wrapping_add(n), Ordering::Release);
    }

    pub(crate) fn pop(&self, dst: &mut [f32]) -> usize {
        let avail = self.available_read();
        let n = dst.len().min(avail);
        if n == 0 {
            return 0;
        }
        let r = self.read_pos.load(Ordering::Relaxed);
        for (i, slot) in dst[..n].iter_mut().enumerate() {
            let idx = r.wrapping_add(i) & VIZ_RING_MASK;
            *slot = unsafe { *self.buf[idx].get() };
        }
        self.read_pos.store(r.wrapping_add(n), Ordering::Release);
        n
    }

    pub(crate) fn drain_all(&self) {
        let w = self.write_pos.load(Ordering::Acquire);
        self.read_pos.store(w, Ordering::Release);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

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
}
