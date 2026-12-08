use std::collections::HashMap;
use std::sync::Arc;

use tokio::sync::{RwLock, mpsc};
use tracing::{debug, info, warn};
use zbus::connection::Builder;
use zbus::object_server::SignalEmitter;
use zbus::zvariant::{ObjectPath, OwnedValue, Value as ZValue};
use zbus::{Connection, interface};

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
    conn: Connection,
    state: Arc<RwLock<MprisState>>,
}

struct MediaPlayer2Root;

#[allow(clippy::unused_self)]
#[interface(name = "org.mpris.MediaPlayer2")]
impl MediaPlayer2Root {
    fn raise(&self) {}
    fn quit(&self) {}

    #[zbus(property)]
    fn can_quit(&self) -> bool {
        false
    }

    #[zbus(property)]
    fn can_raise(&self) -> bool {
        false
    }

    #[zbus(property)]
    fn has_track_list(&self) -> bool {
        false
    }

    #[zbus(property)]
    fn identity(&self) -> String {
        "Swampbox".to_string()
    }

    #[zbus(property)]
    fn desktop_entry(&self) -> String {
        "swampbox".to_string()
    }

    #[zbus(property)]
    fn supported_uri_schemes(&self) -> Vec<String> {
        Vec::new()
    }

    #[zbus(property)]
    fn supported_mime_types(&self) -> Vec<String> {
        Vec::new()
    }
}

struct MediaPlayer2Player {
    state: Arc<RwLock<MprisState>>,
    cmd_tx: mpsc::UnboundedSender<MprisCommand>,
}

#[allow(clippy::unused_self)]
#[interface(name = "org.mpris.MediaPlayer2.Player")]
impl MediaPlayer2Player {
    fn next(&self) {
        let _ = self.cmd_tx.send(MprisCommand::Next);
    }

    fn previous(&self) {
        let _ = self.cmd_tx.send(MprisCommand::Previous);
    }

    fn pause(&self) {
        let _ = self.cmd_tx.send(MprisCommand::Pause);
    }

    fn play_pause(&self) {
        let _ = self.cmd_tx.send(MprisCommand::PlayPause);
    }

    fn stop(&self) {
        let _ = self.cmd_tx.send(MprisCommand::Stop);
    }

    fn play(&self) {
        let _ = self.cmd_tx.send(MprisCommand::Play);
    }

    fn seek(&self, offset_us: i64) {
        let _ = self.cmd_tx.send(MprisCommand::SeekRelativeSecs(
            offset_us as f64 / 1_000_000.0,
        ));
    }

    #[allow(clippy::needless_pass_by_value)]
    fn set_position(&self, track_id: ObjectPath<'_>, position_us: i64) {
        let _ = track_id;
        let secs = (position_us.max(0) as f64) / 1_000_000.0;
        let _ = self.cmd_tx.send(MprisCommand::SetPositionSecs(secs));
    }

    #[zbus(property)]
    async fn playback_status(&self) -> String {
        let s = self.state.read().await;
        if !s.has_track {
            "Stopped".to_string()
        } else if s.playing {
            "Playing".to_string()
        } else {
            "Paused".to_string()
        }
    }

    #[zbus(property)]
    async fn loop_status(&self) -> String {
        let s = self.state.read().await;
        if s.loop_status.is_empty() {
            "None".to_string()
        } else {
            s.loop_status.clone()
        }
    }

    #[zbus(property)]
    fn rate(&self) -> f64 {
        1.0
    }

    #[zbus(property)]
    async fn shuffle(&self) -> bool {
        self.state.read().await.shuffle
    }

    #[zbus(property)]
    async fn metadata(&self) -> HashMap<String, OwnedValue> {
        let s = self.state.read().await;
        build_metadata(&s)
    }

    #[zbus(property)]
    async fn volume(&self) -> f64 {
        f64::from(self.state.read().await.volume) / 100.0
    }

    #[zbus(property)]
    fn set_volume(&self, level: f64) {
        let pct = (level.clamp(0.0, 1.0) * 100.0).round() as u8;
        let _ = self.cmd_tx.send(MprisCommand::SetVolume(pct));
    }

    #[zbus(property)]
    async fn position(&self) -> i64 {
        (self.state.read().await.position_secs.max(0.0) * 1_000_000.0) as i64
    }

    #[zbus(property)]
    fn minimum_rate(&self) -> f64 {
        1.0
    }

    #[zbus(property)]
    fn maximum_rate(&self) -> f64 {
        1.0
    }

    #[zbus(property)]
    async fn can_go_next(&self) -> bool {
        self.state.read().await.can_next
    }

    #[zbus(property)]
    async fn can_go_previous(&self) -> bool {
        self.state.read().await.can_prev
    }

    #[zbus(property)]
    fn can_play(&self) -> bool {
        true
    }

    #[zbus(property)]
    fn can_pause(&self) -> bool {
        true
    }

    #[zbus(property)]
    fn can_seek(&self) -> bool {
        true
    }

    #[zbus(property)]
    fn can_control(&self) -> bool {
        true
    }
}

fn build_metadata(s: &MprisState) -> HashMap<String, OwnedValue> {
    let mut map = HashMap::new();
    if !s.has_track || s.video_id.is_empty() {
        return map;
    }
    let clean_id: String = s
        .video_id
        .chars()
        .map(|c| if c.is_ascii_alphanumeric() { c } else { '_' })
        .collect();
    let track_path = format!("/org/mpris/MediaPlayer2/Swampbox/Track/{clean_id}");
    if let Ok(path) = ObjectPath::try_from(track_path)
        && let Ok(v) = OwnedValue::try_from(ZValue::from(path))
    {
        map.insert("mpris:trackid".to_string(), v);
    }
    let len_us = (s.duration_secs.max(0.0) * 1_000_000.0) as i64;
    if let Ok(v) = OwnedValue::try_from(ZValue::from(len_us)) {
        map.insert("mpris:length".to_string(), v);
    }
    if let Ok(v) = OwnedValue::try_from(ZValue::from(s.title.as_str())) {
        map.insert("xesam:title".to_string(), v);
    }
    let artists: Vec<String> = if s.artists.is_empty() {
        vec!["YouTube Music".to_string()]
    } else {
        s.artists.clone()
    };
    if let Ok(v) = OwnedValue::try_from(ZValue::from(artists)) {
        map.insert("xesam:artist".to_string(), v);
    }
    if !s.album.is_empty()
        && let Ok(v) = OwnedValue::try_from(ZValue::from(s.album.as_str()))
    {
        map.insert("xesam:album".to_string(), v);
    }
    if !s.art_url.is_empty()
        && let Ok(v) = OwnedValue::try_from(ZValue::from(s.art_url.as_str()))
    {
        map.insert("mpris:artUrl".to_string(), v);
    }
    map
}

impl MprisHandle {
    pub async fn start() -> Option<(Self, mpsc::UnboundedReceiver<MprisCommand>)> {
        let (cmd_tx, cmd_rx) = mpsc::unbounded_channel();
        let state = Arc::new(RwLock::new(MprisState::default()));

        let player = MediaPlayer2Player {
            state: Arc::clone(&state),
            cmd_tx,
        };

        let conn = match Builder::session()
            .ok()?
            .name("org.mpris.MediaPlayer2.swampbox")
            .ok()?
            .serve_at("/org/mpris/MediaPlayer2", MediaPlayer2Root)
            .ok()?
            .serve_at("/org/mpris/MediaPlayer2", player)
            .ok()?
            .build()
            .await
        {
            Ok(c) => c,
            Err(e) => {
                warn!("MPRIS2 session bus registration failed (continuing without MPRIS): {e}");
                return None;
            }
        };

        info!("registered native MPRIS2 service at org.mpris.MediaPlayer2.swampbox");
        Some((Self { conn, state }, cmd_rx))
    }

    pub async fn update(&self, next: MprisState) {
        let prev = {
            let mut guard = self.state.write().await;
            let old = guard.clone();
            *guard = next.clone();
            old
        };

        let status_changed = prev.playing != next.playing || prev.has_track != next.has_track;
        let meta_changed = prev.video_id != next.video_id
            || prev.title != next.title
            || prev.art_url != next.art_url
            || (prev.duration_secs - next.duration_secs).abs() > 0.5;
        let nav_changed = prev.can_next != next.can_next || prev.can_prev != next.can_prev;
        let vol_changed = prev.volume != next.volume;

        if !(status_changed || meta_changed || nav_changed || vol_changed) {
            return;
        }

        let Ok(iface_ref) = self
            .conn
            .object_server()
            .interface::<_, MediaPlayer2Player>("/org/mpris/MediaPlayer2")
            .await
        else {
            return;
        };
        let emitter: &SignalEmitter<'_> = iface_ref.signal_emitter();
        if status_changed {
            let _ = iface_ref.get().await.playback_status_changed(emitter).await;
        }
        if meta_changed {
            let _ = iface_ref.get().await.metadata_changed(emitter).await;
        }
        if nav_changed {
            let _ = iface_ref.get().await.can_go_next_changed(emitter).await;
            let _ = iface_ref.get().await.can_go_previous_changed(emitter).await;
        }
        if vol_changed {
            let _ = iface_ref.get().await.volume_changed(emitter).await;
        }
        debug!(
            "MPRIS2 properties updated (playing={}, track={})",
            next.playing, next.video_id
        );
    }
}
