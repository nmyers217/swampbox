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

#[derive(Debug, Clone, Serialize, Deserialize, Default, PartialEq, Eq)]
#[serde(default)]
pub struct TrackRef {
    pub name: String,
    pub id: String,
}

fn default_track_kind() -> String {
    "song".to_string()
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "camelCase", default)]
pub struct Track {
    #[serde(default = "default_track_kind")]
    pub kind: String,
    pub video_id: String,
    pub title: String,
    pub artists: Vec<TrackRef>,
    pub album: Option<TrackRef>,
    pub duration: f64,
    pub thumb: String,
    pub playlist_id: String,
    pub params: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub like_status: Option<String>,
    #[serde(flatten)]
    pub extra: serde_json::Map<String, serde_json::Value>,
}

impl Default for Track {
    fn default() -> Self {
        Self {
            kind: default_track_kind(),
            video_id: String::new(),
            title: String::new(),
            artists: Vec::new(),
            album: None,
            duration: 0.0,
            thumb: String::new(),
            playlist_id: String::new(),
            params: String::new(),
            like_status: None,
            extra: serde_json::Map::new(),
        }
    }
}

impl Track {
    pub fn from_value(value: serde_json::Value) -> Option<Self> {
        let track: Self = serde_json::from_value(value).ok()?;
        (!track.video_id.is_empty()).then_some(track)
    }

    pub fn minimal(
        video_id: impl Into<String>,
        playlist_id: impl Into<String>,
        params: impl Into<String>,
    ) -> Self {
        Self {
            video_id: video_id.into(),
            playlist_id: playlist_id.into(),
            params: params.into(),
            ..Self::default()
        }
    }

    pub fn artist_names(&self) -> Vec<String> {
        self.artists
            .iter()
            .filter(|a| !a.name.is_empty())
            .map(|a| a.name.clone())
            .collect()
    }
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

const fn default_offline_max_mb() -> u64 {
    2048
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
    #[serde(default)]
    pub crossfade_secs: u8,
    #[serde(default)]
    pub trim_silence: bool,
    #[serde(default = "default_offline_max_mb")]
    pub offline_max_mb: u64,
}

impl Default for StartConfig {
    fn default() -> Self {
        Self {
            start_paused: false,
            start_volume: StartVolume::default(),
            browser: String::new(),
            idle_stop_minutes: None,
            normalize_loudness: true,
            crossfade_secs: 0,
            trim_silence: false,
            offline_max_mb: default_offline_max_mb(),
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

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn track_roundtrips_json_and_preserves_extra_fields() {
        let raw = json!({
            "kind": "song",
            "videoId": "dQw4w9WgXcQ",
            "title": "Never Gonna Give You Up",
            "artists": [{ "name": "Rick Astley", "id": "UC123" }],
            "album": { "name": "Whenever You Need Somebody", "id": "MPREb_123" },
            "duration": 213,
            "thumb": "https://lh3.googleusercontent.com/abc",
            "playlistId": "PL123",
            "params": "wAEB",
            "likeStatus": "LIKE",
            "radio": { "playlistId": "RDAMVMdQw4w9WgXcQ", "params": "" }
        });

        let track = Track::from_value(raw).expect("valid track");
        assert_eq!(track.video_id, "dQw4w9WgXcQ");
        assert_eq!(track.title, "Never Gonna Give You Up");
        assert_eq!(track.artist_names(), vec!["Rick Astley"]);
        assert_eq!(
            track.album.as_ref().map(|a| a.name.as_str()),
            Some("Whenever You Need Somebody")
        );
        assert!((track.duration - 213.0).abs() < f64::EPSILON);
        assert_eq!(track.like_status.as_deref(), Some("LIKE"));
        assert!(track.extra.contains_key("radio"));

        let back = serde_json::to_value(&track).unwrap();
        assert_eq!(back["videoId"], "dQw4w9WgXcQ");
        assert_eq!(back["likeStatus"], "LIKE");
        assert_eq!(back["radio"]["playlistId"], "RDAMVMdQw4w9WgXcQ");

        assert!(Track::from_value(json!({ "title": "No videoId" })).is_none());
    }
}
