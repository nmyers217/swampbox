use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "kebab-case")]
pub enum EngineStatus {
    #[default]
    Stopped,
    Starting,
    Ready,
    Signin,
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

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
#[serde(rename_all = "camelCase")]
pub struct EngineSnapshot {
    pub status: EngineStatus,
    pub error: String,
    pub pid: u32,
    pub version: String,
    pub art_base_url: String,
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

const fn default_true() -> bool {
    true
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct StartConfig {
    #[serde(default)]
    pub start_paused: bool,
    #[serde(default)]
    pub start_volume: StartVolume,
    #[serde(default)]
    pub browser: String,
    #[serde(default)]
    pub idle_stop_minutes: Option<u64>,
    #[serde(default = "default_true")]
    pub normalize_loudness: bool,
}

impl Default for StartConfig {
    fn default() -> Self {
        Self {
            start_paused: false,
            start_volume: StartVolume::default(),
            browser: String::new(),
            idle_stop_minutes: None,
            normalize_loudness: true,
        }
    }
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
