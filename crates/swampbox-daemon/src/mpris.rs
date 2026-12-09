#![allow(unsafe_code)]

use std::ffi::{CString, c_char, c_double, c_int, c_void};
use std::os::fd::{AsRawFd, RawFd};

use tokio::io::unix::AsyncFd;
use tokio::sync::mpsc;
use tracing::{debug, info, warn};

#[derive(Debug, Clone)]
pub enum MprisCommand {
    Play,
    Pause,
    PlayPause,
    Stop,
    Next,
    Previous,
    SeekRelativeSecs(f64),
    SetPositionSecs(f64),
    SetVolume(u8),
}

#[derive(Debug, Clone, Default, PartialEq)]
pub struct MprisState {
    pub playing: bool,
    pub has_track: bool,
    pub video_id: String,
    pub title: String,
    pub artists: Vec<String>,
    pub album: String,
    pub art_url: String,
    pub position_secs: f64,
    pub duration_secs: f64,
    pub volume: u8,
    pub can_next: bool,
    pub can_prev: bool,
    pub loop_status: String,
    pub shuffle: bool,
}

#[derive(Debug, Clone)]
pub struct MprisHandle {
    state_tx: mpsc::UnboundedSender<MprisState>,
}

#[repr(C)]
struct MprisRaw {
    _private: [u8; 0],
}

#[repr(C)]
struct MprisStateC {
    playing: bool,
    has_track: bool,
    track_id_path: *const c_char,
    title: *const c_char,
    artists: *const *const c_char,
    artist_count: usize,
    album: *const c_char,
    art_url: *const c_char,
    position_secs: c_double,
    duration_secs: c_double,
    volume: u8,
    can_next: bool,
    can_prev: bool,
    loop_status: *const c_char,
    shuffle: bool,
}

type CmdCallback = extern "C" fn(*mut c_void, i32, c_double);

unsafe extern "C" {
    fn swampbox_mpris_new(on_cmd: CmdCallback, ud: *mut c_void) -> *mut MprisRaw;
    fn swampbox_mpris_fd(m: *mut MprisRaw) -> c_int;
    fn swampbox_mpris_process(m: *mut MprisRaw) -> c_int;
    fn swampbox_mpris_update(m: *mut MprisRaw, next: *const MprisStateC);
    fn swampbox_mpris_free(m: *mut MprisRaw);
}

extern "C" fn on_mpris_cmd(ud: *mut c_void, kind: i32, arg: c_double) {
    if ud.is_null() {
        return;
    }
    let tx = unsafe { &*(ud.cast::<mpsc::UnboundedSender<MprisCommand>>()) };
    let cmd = match kind {
        1 => MprisCommand::Play,
        2 => MprisCommand::Pause,
        3 => MprisCommand::PlayPause,
        4 => MprisCommand::Stop,
        5 => MprisCommand::Next,
        6 => MprisCommand::Previous,
        7 => MprisCommand::SeekRelativeSecs(arg),
        8 => MprisCommand::SetPositionSecs(arg.max(0.0)),
        9 => MprisCommand::SetVolume((arg.clamp(0.0, 1.0) * 100.0).round() as u8),
        _ => return,
    };
    let _ = tx.send(cmd);
}

struct MprisBus {
    raw: *mut MprisRaw,
    fd: c_int,
    cmd_tx_ptr: *mut mpsc::UnboundedSender<MprisCommand>,
}

// SAFETY: `MprisBus` is owned exclusively by a single Tokio task and never accessed concurrently.
unsafe impl Send for MprisBus {}
unsafe impl Sync for MprisBus {}

impl AsRawFd for MprisBus {
    fn as_raw_fd(&self) -> RawFd {
        self.fd
    }
}

impl Drop for MprisBus {
    fn drop(&mut self) {
        if !self.raw.is_null() {
            unsafe { swampbox_mpris_free(self.raw) };
        }
        if !self.cmd_tx_ptr.is_null() {
            unsafe { drop(Box::from_raw(self.cmd_tx_ptr)) };
        }
    }
}

fn to_cstr(s: &str) -> CString {
    let clean = s.replace('\0', "");
    CString::new(clean).unwrap_or_default()
}

fn apply_state(raw: *mut MprisRaw, s: &MprisState) {
    let track_id_path = if s.has_track && !s.video_id.is_empty() {
        let clean_id: String = s
            .video_id
            .chars()
            .map(|c| if c.is_ascii_alphanumeric() { c } else { '_' })
            .collect();
        to_cstr(&format!(
            "/org/mpris/MediaPlayer2/Swampbox/Track/{clean_id}"
        ))
    } else {
        CString::default()
    };
    let title = to_cstr(&s.title);
    let album = to_cstr(&s.album);
    let art_url = to_cstr(&s.art_url);
    let loop_status = to_cstr(if s.loop_status.is_empty() {
        "None"
    } else {
        &s.loop_status
    });
    let artist_cstrs: Vec<CString> = s.artists.iter().map(|a| to_cstr(a)).collect();
    let artist_ptrs: Vec<*const c_char> = artist_cstrs.iter().map(|c| c.as_ptr()).collect();

    let c_state = MprisStateC {
        playing: s.playing,
        has_track: s.has_track,
        track_id_path: track_id_path.as_ptr(),
        title: title.as_ptr(),
        artists: if artist_ptrs.is_empty() {
            std::ptr::null()
        } else {
            artist_ptrs.as_ptr()
        },
        artist_count: artist_ptrs.len(),
        album: album.as_ptr(),
        art_url: art_url.as_ptr(),
        position_secs: s.position_secs,
        duration_secs: s.duration_secs,
        volume: s.volume,
        can_next: s.can_next,
        can_prev: s.can_prev,
        loop_status: loop_status.as_ptr(),
        shuffle: s.shuffle,
    };

    unsafe { swampbox_mpris_update(raw, &raw const c_state) };
}

impl MprisHandle {
    pub fn start() -> Option<(Self, mpsc::UnboundedReceiver<MprisCommand>)> {
        let (cmd_tx, cmd_rx) = mpsc::unbounded_channel();
        let cmd_tx_ptr = Box::into_raw(Box::new(cmd_tx));

        let raw = unsafe { swampbox_mpris_new(on_mpris_cmd, cmd_tx_ptr.cast::<c_void>()) };
        if raw.is_null() {
            unsafe { drop(Box::from_raw(cmd_tx_ptr)) };
            warn!("MPRIS2 session bus registration failed (continuing without MPRIS)");
            return None;
        }

        let fd = unsafe { swampbox_mpris_fd(raw) };
        let bus = MprisBus {
            raw,
            fd,
            cmd_tx_ptr,
        };
        // SAFETY: `bus` owns the `sd_bus` fd for the entire lifetime of `AsyncFd<MprisBus>`.
        let Ok(async_fd) = (unsafe { AsyncFd::register(bus) }) else {
            warn!("MPRIS2 fd watch failed (continuing without MPRIS)");
            return None;
        };

        let (state_tx, mut state_rx) = mpsc::unbounded_channel::<MprisState>();
        tokio::spawn(async move {
            // Drain any initial handshake messages before waiting.
            while unsafe { swampbox_mpris_process(async_fd.get_ref().raw) } > 0 {}

            loop {
                tokio::select! {
                    ready = async_fd.readable() => {
                        let Ok(mut guard) = ready else { break };
                        let mut err = false;
                        loop {
                            let r = unsafe { swampbox_mpris_process(async_fd.get_ref().raw) };
                            if r < 0 {
                                err = true;
                                break;
                            }
                            if r == 0 {
                                break;
                            }
                        }
                        if err {
                            break;
                        }
                        guard.clear_ready();
                    }
                    maybe_state = state_rx.recv() => {
                        let Some(next) = maybe_state else { break };
                        apply_state(async_fd.get_ref().raw, &next);
                        debug!(
                            "MPRIS2 properties updated (playing={}, track={})",
                            next.playing, next.video_id
                        );
                    }
                }
            }
        });

        info!("registered native MPRIS2 service at org.mpris.MediaPlayer2.swampbox (sd-bus)");
        Some((Self { state_tx }, cmd_rx))
    }

    pub fn update(&self, next: MprisState) {
        let _ = self.state_tx.send(next);
    }
}
