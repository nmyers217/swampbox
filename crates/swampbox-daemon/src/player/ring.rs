#![allow(unsafe_code)]

use std::cell::UnsafeCell;
use std::sync::atomic::{AtomicUsize, Ordering};

/// Lock-free single-producer, single-consumer ring buffer for f32 PCM samples.
/// `N` must be a power of two.
pub(crate) struct SpscRing<const N: usize> {
    buf: Box<[UnsafeCell<f32>; N]>,
    read_pos: AtomicUsize,
    write_pos: AtomicUsize,
}

unsafe impl<const N: usize> Sync for SpscRing<N> {}
unsafe impl<const N: usize> Send for SpscRing<N> {}

impl<const N: usize> SpscRing<N> {
    const MASK: usize = N - 1;

    pub(crate) fn new() -> Self {
        const {
            assert!(
                N.is_power_of_two(),
                "SpscRing capacity must be a power of two"
            );
        };
        let vec: Vec<UnsafeCell<f32>> = (0..N).map(|_| UnsafeCell::new(0.0)).collect();
        let boxed: Box<[UnsafeCell<f32>; N]> = vec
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
        self.write_pos
            .load(Ordering::Acquire)
            .wrapping_sub(self.read_pos.load(Ordering::Relaxed))
    }

    #[inline]
    pub(crate) fn available_write(&self) -> usize {
        N.saturating_sub(self.available_read())
    }

    pub(crate) fn push(&self, samples: &[f32]) -> usize {
        let n = samples.len().min(self.available_write());
        if n == 0 {
            return 0;
        }
        let w = self.write_pos.load(Ordering::Relaxed);
        for (i, &s) in samples[..n].iter().enumerate() {
            unsafe { *self.buf[w.wrapping_add(i) & Self::MASK].get() = s };
        }
        self.write_pos.store(w.wrapping_add(n), Ordering::Release);
        n
    }

    /// Push interleaved stereo PCM as mono downmix `(L + R) * 0.5 * scale`.
    /// Non-blocking: writes up to available space and silently drops overflow.
    #[inline]
    pub(crate) fn push_stereo_mono(&self, interleaved: &[f32], scale: f32) {
        let frames = interleaved.len() / 2;
        if frames == 0 {
            return;
        }
        let w = self.write_pos.load(Ordering::Relaxed);
        let r = self.read_pos.load(Ordering::Acquire);
        let n = frames.min(N.saturating_sub(w.wrapping_sub(r)));
        if n == 0 {
            return;
        }
        let start_frame = frames - n;
        for i in 0..n {
            let base = (start_frame + i) * 2;
            let mono = f32::midpoint(interleaved[base], interleaved[base + 1]) * scale;
            unsafe { *self.buf[w.wrapping_add(i) & Self::MASK].get() = mono.clamp(-1.0, 1.0) };
        }
        self.write_pos.store(w.wrapping_add(n), Ordering::Release);
    }

    pub(crate) fn pop(&self, dst: &mut [f32]) -> usize {
        let n = dst.len().min(self.available_read());
        if n == 0 {
            return 0;
        }
        let r = self.read_pos.load(Ordering::Relaxed);
        for (i, slot) in dst[..n].iter_mut().enumerate() {
            *slot = unsafe { *self.buf[r.wrapping_add(i) & Self::MASK].get() };
        }
        self.read_pos.store(r.wrapping_add(n), Ordering::Release);
        n
    }

    pub(crate) fn clear(&self) {
        let w = self.write_pos.load(Ordering::Acquire);
        self.read_pos.store(w, Ordering::Release);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn spsc_ring_roundtrip() {
        let ring = SpscRing::<65_536>::new();
        let src: Vec<f32> = (0..1000).map(|i| i as f32 * 0.001).collect();
        assert_eq!(ring.push(&src), 1000);
        assert_eq!(ring.available_read(), 1000);
        let mut dst = vec![0.0f32; 1000];
        assert_eq!(ring.pop(&mut dst), 1000);
        assert_eq!(src, dst);
        assert_eq!(ring.available_read(), 0);
    }
}
