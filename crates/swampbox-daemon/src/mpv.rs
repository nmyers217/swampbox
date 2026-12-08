#![allow(unsafe_code)]

use std::ffi::{CStr, CString, c_char, c_double, c_int, c_void};
use std::ptr;
use std::sync::mpsc as std_mpsc;
use std::thread;
use std::time::{Duration, Instant};

use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::EqConfig;
use tokio::sync::mpsc;
use tracing::{debug, info, warn};

#[repr(C)]
struct MpvHandle {
    _private: [u8; 0],
}

#[repr(C)]
struct MpvEventRaw {
    event_id: c_int,
    error: c_int,
    reply_userdata: u64,
    data: *mut c_void,
}

#[repr(C)]
struct MpvEventEndFile {
    reason: c_int,
    error: c_int,
}

const MPV_EVENT_SHUTDOWN: c_int = 1;
const MPV_EVENT_START_FILE: c_int = 6;
const MPV_EVENT_END_FILE: c_int = 7;
const MPV_EVENT_FILE_LOADED: c_int = 8;
const MPV_EVENT_PLAYBACK_RESTART: c_int = 21;

const MPV_END_FILE_REASON_EOF: c_int = 0;
const MPV_END_FILE_REASON_ERROR: c_int = 4;

#[link(name = "mpv")]
unsafe extern "C" {
    fn mpv_create() -> *mut MpvHandle;
    fn mpv_initialize(ctx: *mut MpvHandle) -> c_int;
    fn mpv_terminate_destroy(ctx: *mut MpvHandle);
    fn mpv_set_option_string(
        ctx: *mut MpvHandle,
        name: *const c_char,
        data: *const c_char,
    ) -> c_int;
    fn mpv_set_property_string(
        ctx: *mut MpvHandle,
        name: *const c_char,
        data: *const c_char,
    ) -> c_int;
    fn mpv_get_property_string(ctx: *mut MpvHandle, name: *const c_char) -> *mut c_char;
    fn mpv_command(ctx: *mut MpvHandle, args: *const *const c_char) -> c_int;
    fn mpv_wait_event(ctx: *mut MpvHandle, timeout: c_double) -> *mut MpvEventRaw;
    fn mpv_wakeup(ctx: *mut MpvHandle);
    fn mpv_free(data: *mut c_void);
    fn mpv_error_string(error: c_int) -> *const c_char;
}

#[derive(Debug, Clone)]
pub enum MpvCmd {
    LoadUrl {
        url: String,
        user_agent: String,
        start_paused: bool,
        seek_secs: f64,
    },
    SetPaused(bool),
    Seek(f64),
    SetVolume(u8),
    SetMuted(bool),
    SetEq(EqConfig),
    Stop,
    Shutdown,
}

#[derive(Debug, Clone)]
pub enum MpvEvent {
    State {
        playing: bool,
        buffering: bool,
        position: f64,
        duration: f64,
    },
    Ended,
    Error(String),
}

#[derive(Debug, Clone)]
pub struct MpvPlayer {
    cmd_tx: std_mpsc::Sender<MpvCmd>,
    wakeup_handle: usize,
}

impl MpvPlayer {
    pub fn spawn() -> Result<(Self, mpsc::UnboundedReceiver<MpvEvent>)> {
        let (cmd_tx, cmd_rx) = std_mpsc::channel::<MpvCmd>();
        let (evt_tx, evt_rx) = mpsc::unbounded_channel::<MpvEvent>();
        let (init_tx, init_rx) = std_mpsc::sync_channel::<Result<usize>>(1);

        thread::Builder::new()
            .name("swampbox-mpv".to_string())
            .spawn(move || run_mpv_thread(cmd_rx, evt_tx, init_tx))
            .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("mpv thread: {e}")))?;

        let wakeup_handle = init_rx.recv().map_err(|_| {
            SwampboxError::new(ErrorCode::AudioFailed, "mpv thread exited during init")
        })??;

        Ok((
            Self {
                cmd_tx,
                wakeup_handle,
            },
            evt_rx,
        ))
    }

    pub fn send(&self, cmd: MpvCmd) -> Result<()> {
        self.cmd_tx
            .send(cmd)
            .map_err(|_| SwampboxError::new(ErrorCode::AudioFailed, "mpv thread stopped"))?;
        if self.wakeup_handle != 0 {
            unsafe {
                mpv_wakeup(self.wakeup_handle as *mut MpvHandle);
            }
        }
        Ok(())
    }
}

#[allow(clippy::needless_pass_by_value)]
fn run_mpv_thread(
    cmd_rx: std_mpsc::Receiver<MpvCmd>,
    evt_tx: mpsc::UnboundedSender<MpvEvent>,
    init_tx: std_mpsc::SyncSender<Result<usize>>,
) {
    let ctx = unsafe { mpv_create() };
    if ctx.is_null() {
        let _ = init_tx.send(Err(SwampboxError::new(
            ErrorCode::AudioFailed,
            "mpv_create failed",
        )));
        return;
    }

    for (k, v) in [
        ("vo", "null"),
        ("vid", "no"),
        ("video", "no"),
        ("ao", "pipewire,pulse,auto"),
        ("audio-client-name", "Swampbox"),
        ("gapless-audio", "yes"),
        ("ytdl", "no"),
        ("cache", "yes"),
        ("demuxer-max-bytes", "16MiB"),
        ("demuxer-readahead-secs", "20"),
        ("idle", "yes"),
        ("keep-open", "no"),
        ("terminal", "no"),
    ] {
        set_opt(ctx, k, v);
    }

    let rc = unsafe { mpv_initialize(ctx) };
    if rc < 0 {
        let msg = mpv_err_str(rc);
        unsafe { mpv_terminate_destroy(ctx) };
        let _ = init_tx.send(Err(SwampboxError::new(
            ErrorCode::AudioFailed,
            format!("mpv_initialize failed: {msg}"),
        )));
        return;
    }

    info!("in-process libmpv audio engine initialized (PipeWire)");
    let _ = init_tx.send(Ok(ctx as usize));

    let mut pending_seek: f64 = 0.0;
    let mut last_tick = Instant::now();
    let mut loading = false;

    loop {
        // Drain all queued commands before waiting on events.
        let mut should_exit = false;
        while let Ok(cmd) = cmd_rx.try_recv() {
            match cmd {
                MpvCmd::LoadUrl {
                    url,
                    user_agent,
                    start_paused,
                    seek_secs,
                } => {
                    if !user_agent.is_empty() {
                        set_prop(ctx, "user-agent", &user_agent);
                    }
                    set_prop(ctx, "pause", if start_paused { "yes" } else { "no" });
                    pending_seek = if seek_secs > 1.0 { seek_secs } else { 0.0 };
                    loading = true;
                    let rc = run_cmd(ctx, &["loadfile", &url, "replace"]);
                    if rc < 0 {
                        let _ = evt_tx.send(MpvEvent::Error(format!(
                            "loadfile failed: {}",
                            mpv_err_str(rc)
                        )));
                    }
                }
                MpvCmd::SetPaused(paused) => {
                    set_prop(ctx, "pause", if paused { "yes" } else { "no" });
                    emit_state(ctx, &evt_tx, loading);
                }
                MpvCmd::Seek(secs) => {
                    let s = format!("{:.3}", secs.max(0.0));
                    let _ = run_cmd(ctx, &["seek", &s, "absolute"]);
                    emit_state(ctx, &evt_tx, loading);
                }
                MpvCmd::SetVolume(level) => {
                    let s = level.min(100).to_string();
                    set_prop(ctx, "volume", &s);
                }
                MpvCmd::SetMuted(muted) => {
                    set_prop(ctx, "mute", if muted { "yes" } else { "no" });
                }
                MpvCmd::SetEq(eq) => {
                    let af = build_lavfi_eq(&eq);
                    debug!("libmpv af -> {af:?}");
                    set_prop(ctx, "af", &af);
                }
                MpvCmd::Stop => {
                    loading = false;
                    let _ = run_cmd(ctx, &["stop"]);
                    emit_state(ctx, &evt_tx, false);
                }
                MpvCmd::Shutdown => {
                    should_exit = true;
                    break;
                }
            }
        }
        if should_exit {
            break;
        }

        let ev_ptr = unsafe { mpv_wait_event(ctx, 0.25) };
        if !ev_ptr.is_null() {
            let ev = unsafe { &*ev_ptr };
            match ev.event_id {
                MPV_EVENT_SHUTDOWN => break,
                MPV_EVENT_START_FILE => {
                    loading = true;
                    emit_state(ctx, &evt_tx, true);
                }
                MPV_EVENT_FILE_LOADED => {
                    loading = false;
                    if pending_seek > 1.0 {
                        let s = format!("{pending_seek:.3}");
                        let _ = run_cmd(ctx, &["seek", &s, "absolute"]);
                        pending_seek = 0.0;
                    }
                    emit_state(ctx, &evt_tx, false);
                }
                MPV_EVENT_PLAYBACK_RESTART => {
                    loading = false;
                    emit_state(ctx, &evt_tx, false);
                }
                MPV_EVENT_END_FILE => {
                    loading = false;
                    if !ev.data.is_null() {
                        let end = unsafe { &*(ev.data as *const MpvEventEndFile) };
                        if end.reason == MPV_END_FILE_REASON_EOF {
                            let _ = evt_tx.send(MpvEvent::Ended);
                        } else if end.reason == MPV_END_FILE_REASON_ERROR {
                            let _ = evt_tx.send(MpvEvent::Error(format!(
                                "playback error: {}",
                                mpv_err_str(end.error)
                            )));
                        }
                    }
                }
                _ => {}
            }
        }

        if last_tick.elapsed() >= Duration::from_millis(500) {
            last_tick = Instant::now();
            if get_bool(ctx, "idle-active") == Some(false) {
                emit_state(ctx, &evt_tx, loading);
            }
        }
    }

    unsafe { mpv_terminate_destroy(ctx) };
    info!("in-process libmpv audio engine shut down");
}

fn emit_state(ctx: *mut MpvHandle, evt_tx: &mpsc::UnboundedSender<MpvEvent>, loading: bool) {
    let idle = get_bool(ctx, "idle-active").unwrap_or(true);
    let paused = get_bool(ctx, "pause").unwrap_or(true);
    let paused_for_cache = get_bool(ctx, "paused-for-cache").unwrap_or(false);
    let position = get_f64(ctx, "time-pos").unwrap_or(0.0).max(0.0);
    let duration = get_f64(ctx, "duration").unwrap_or(0.0).max(0.0);
    let playing = !idle && !paused;
    let buffering = loading || paused_for_cache;
    let _ = evt_tx.send(MpvEvent::State {
        playing,
        buffering,
        position,
        duration,
    });
}

/// Build an FFmpeg `lavfi` audio filter string matching Swampbox's 10-band EQ (`32..16000` Hz),
/// preamp gain, and optional loudness normalization (`dynaudnorm`).
pub fn build_lavfi_eq(eq: &EqConfig) -> String {
    const FREQS: [u32; 10] = [32, 64, 125, 250, 500, 1000, 2000, 4000, 8000, 16000];
    if !eq.enabled {
        return String::new();
    }
    let mut filters = Vec::new();
    if eq.preamp.abs() >= 0.05 {
        filters.push(format!("volume={:.2}dB", eq.preamp.clamp(-12.0, 12.0)));
    }
    for (idx, (&freq, &raw_gain)) in FREQS.iter().zip(eq.bands.iter()).enumerate() {
        let g = raw_gain.clamp(-12.0, 12.0);
        if g.abs() < 0.05 {
            continue;
        }
        if idx == 0 {
            filters.push(format!("lowshelf=f={freq}:g={g:.2}"));
        } else if idx == FREQS.len() - 1 {
            filters.push(format!("highshelf=f={freq}:g={g:.2}"));
        } else {
            filters.push(format!("equalizer=f={freq}:t=q:w=1.0:g={g:.2}"));
        }
    }
    if eq.loudness {
        filters.push("dynaudnorm=f=150:g=15".to_string());
    }
    if filters.is_empty() {
        String::new()
    } else {
        format!("lavfi=[{}]", filters.join(","))
    }
}

fn set_opt(ctx: *mut MpvHandle, key: &str, val: &str) {
    if let (Ok(k), Ok(v)) = (CString::new(key), CString::new(val)) {
        let rc = unsafe { mpv_set_option_string(ctx, k.as_ptr(), v.as_ptr()) };
        if rc < 0 {
            warn!("mpv set_option({key}={val}) failed: {}", mpv_err_str(rc));
        }
    }
}

fn set_prop(ctx: *mut MpvHandle, key: &str, val: &str) {
    if let (Ok(k), Ok(v)) = (CString::new(key), CString::new(val)) {
        let rc = unsafe { mpv_set_property_string(ctx, k.as_ptr(), v.as_ptr()) };
        if rc < 0 {
            debug!("mpv set_property({key}={val}) failed: {}", mpv_err_str(rc));
        }
    }
}

fn get_prop_string(ctx: *mut MpvHandle, key: &str) -> Option<String> {
    let k = CString::new(key).ok()?;
    let ptr = unsafe { mpv_get_property_string(ctx, k.as_ptr()) };
    if ptr.is_null() {
        return None;
    }
    let out = unsafe { CStr::from_ptr(ptr) }
        .to_string_lossy()
        .into_owned();
    unsafe { mpv_free(ptr.cast()) };
    Some(out)
}

fn get_bool(ctx: *mut MpvHandle, key: &str) -> Option<bool> {
    match get_prop_string(ctx, key)?.as_str() {
        "yes" | "true" | "1" => Some(true),
        "no" | "false" | "0" => Some(false),
        _ => None,
    }
}

fn get_f64(ctx: *mut MpvHandle, key: &str) -> Option<f64> {
    get_prop_string(ctx, key)?.parse::<f64>().ok()
}

fn run_cmd(ctx: *mut MpvHandle, parts: &[&str]) -> c_int {
    let cstrings: Vec<CString> = parts.iter().filter_map(|s| CString::new(*s).ok()).collect();
    if cstrings.len() != parts.len() {
        return -1;
    }
    let mut ptrs: Vec<*const c_char> = cstrings.iter().map(|s| s.as_ptr()).collect();
    ptrs.push(ptr::null());
    unsafe { mpv_command(ctx, ptrs.as_ptr()) }
}

fn mpv_err_str(code: c_int) -> String {
    let ptr = unsafe { mpv_error_string(code) };
    if ptr.is_null() {
        format!("mpv error {code}")
    } else {
        unsafe { CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn builds_empty_filter_when_disabled_or_flat() {
        assert_eq!(build_lavfi_eq(&EqConfig::default()), "");
        let enabled_flat = EqConfig {
            enabled: true,
            ..EqConfig::default()
        };
        assert_eq!(build_lavfi_eq(&enabled_flat), "");
    }

    #[test]
    fn builds_lavfi_filter_with_preamp_bands_and_loudness() {
        let mut bands = [0.0; 10];
        bands[0] = 4.0;
        bands[5] = -2.5;
        bands[9] = 3.0;
        let eq = EqConfig {
            enabled: true,
            bands,
            preamp: -1.5,
            loudness: true,
        };
        let af = build_lavfi_eq(&eq);
        assert!(af.starts_with("lavfi=["));
        assert!(af.contains("volume=-1.50dB"));
        assert!(af.contains("lowshelf=f=32:g=4.00"));
        assert!(af.contains("equalizer=f=1000:t=q:w=1.0:g=-2.50"));
        assert!(af.contains("highshelf=f=16000:g=3.00"));
        assert!(af.contains("dynaudnorm"));
    }
}
