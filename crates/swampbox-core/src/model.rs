use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "kebab-case")]
pub enum EngineStatus {
    #[default]
    Stopped,
    Starting,
    Ready,
    Consent,
    Signin,
    Recycling,
    Error,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "UPPERCASE")]
pub enum RepeatMode {
    #[default]
    None,
    All,
    One,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "UPPERCASE")]
pub enum LikeStatus {
    Like,
    Dislike,
    #[default]
    Indifferent,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum TransportAction {
    Play,
    Pause,
    Toggle,
    Next,
    Previous,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum LibrarySection {
    Playlists,
    Songs,
    Albums,
    Artists,
    History,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum QueueAddMode {
    Next,
    End,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum SearchFilter {
    Songs,
    Videos,
    Albums,
    Artists,
    Playlists,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ConsentDecision {
    Accept,
    Reject,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(rename_all = "camelCase")]
pub struct EngineSnapshot {
    pub status: EngineStatus,
    pub error: String,
    pub pid: u32,
    pub browser: String,
    pub version: String,
    pub heap_mb: f64,
    pub renderer_mb: f64,
    pub visible: bool,
    pub art_base_url: String,
    pub browsers: Vec<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(rename_all = "camelCase", default)]
pub struct AccountSnapshot {
    pub signed_in: bool,
    pub premium: bool,
    pub name: String,
    pub email: String,
    pub avatar: String,
    pub delegated_session_id: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
#[serde(rename_all = "camelCase", default)]
pub struct AccountChannel {
    pub name: String,
    pub handle: String,
    pub avatar: String,
    pub page_id: String,
    pub selected: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(rename_all = "camelCase")]
pub struct ArtistRef {
    pub name: String,
    #[serde(default)]
    pub id: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(rename_all = "camelCase")]
pub struct AlbumRef {
    pub name: String,
    #[serde(default)]
    pub id: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(rename_all = "camelCase")]
pub struct PlayerSnapshot {
    pub state: String,
    pub video_id: String,
    pub title: String,
    pub artist: String,
    #[serde(default)]
    pub artists: Vec<ArtistRef>,
    #[serde(default)]
    pub album: Option<AlbumRef>,
    pub thumb: String,
    pub position: f64,
    pub duration: f64,
    pub volume: u8,
    pub muted: bool,
    pub repeat: RepeatMode,
    pub shuffled: bool,
    pub like_status: String,
    pub queue_index: i64,
    pub queue_length: usize,
    pub ad: bool,
    pub ad_skippable: bool,
    pub ad_position: f64,
    pub ad_duration: f64,
    pub quality: String,
    pub timestamp_ms: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct EqConfig {
    pub enabled: bool,
    pub bands: [f64; 10],
    pub preamp: f64,
    pub loudness: bool,
}

impl Default for EqConfig {
    fn default() -> Self {
        Self {
            enabled: false,
            bands: [0.0; 10],
            preamp: 0.0,
            loudness: false,
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct StartConfig {
    #[serde(default)]
    pub start_paused: bool,
    #[serde(default)]
    pub start_volume: StartVolume,
    #[serde(default)]
    pub browser: String,
    #[serde(default)]
    pub brave_ad_block: bool,
    #[serde(default)]
    pub recycle_heap_mb: Option<u64>,
    #[serde(default)]
    pub recycle_hours: Option<u64>,
    #[serde(default)]
    pub idle_stop_minutes: Option<u64>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
#[serde(untagged)]
pub enum StartVolume {
    #[default]
    Last,
    Percent(u8),
    Raw(String),
}

impl StartVolume {
    pub fn as_percent(&self) -> Option<u8> {
        match self {
            Self::Last => None,
            Self::Percent(v) => Some((*v).min(100)),
            Self::Raw(s) => s.trim().parse::<u8>().ok().map(|v| v.min(100)),
        }
    }
}
