#![allow(unsafe_code)]

use std::cell::UnsafeCell;
use std::ffi::{c_float, c_int, c_void};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tracing::info;

use super::dsp::{DspParams, RtDsp};
use super::ring::SpscRing;
use super::visualizer::VisualizerTap;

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

pub(crate) struct SharedAudio {
    pub(crate) ring: SpscRing,
    dsp_params: Mutex<DspParams>,
    dsp_version: AtomicU64,
    pub(crate) played_frames: AtomicU64,
    paused: AtomicBool,
    rt_dsp: UnsafeCell<RtDsp>,
    viz_tap: Arc<VisualizerTap>,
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
        shared.viz_tap.push_stereo(&slice[..popped], rt.cur_gain());
        shared
            .played_frames
            .fetch_add((popped / 2) as u64, Ordering::Relaxed);
    }
}

pub(crate) struct PipeWireOut {
    raw: *mut SwampboxPw,
    pub(crate) shared: Box<SharedAudio>,
    pub(crate) sample_rate: u32,
}

impl PipeWireOut {
    pub(crate) fn open(
        sample_rate: u32,
        initial_params: DspParams,
        paused: bool,
        viz_tap: Arc<VisualizerTap>,
    ) -> Result<Self> {
        viz_tap.set_sample_rate(sample_rate);
        let mut shared = Box::new(SharedAudio {
            ring: SpscRing::new(),
            dsp_params: Mutex::new(initial_params),
            dsp_version: AtomicU64::new(1),
            played_frames: AtomicU64::new(0),
            paused: AtomicBool::new(paused),
            rt_dsp: UnsafeCell::new(RtDsp::new(initial_params, 1)),
            viz_tap,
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

    pub(crate) fn set_active(&self, active: bool) {
        self.shared.paused.store(!active, Ordering::Release);
        unsafe { swampbox_pw_set_active(self.raw, i32::from(active)) };
    }

    pub(crate) fn update_dsp(&self, params: DspParams) {
        if let Ok(mut guard) = self.shared.dsp_params.lock() {
            *guard = params;
            self.shared.dsp_version.fetch_add(1, Ordering::Release);
        }
    }

    pub(crate) fn clear_ring(&self) {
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
