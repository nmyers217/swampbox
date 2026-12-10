use serde::{Deserialize, Deserializer, Serialize, Serializer};
use serde_json::{Map, Value, json};

macro_rules! string_enum {
    ($name:ident { $($variant:ident => $wire:literal),+ $(,)? }) => {
        impl $name {
            pub const fn as_str(self) -> &'static str {
                match self {
                    $(Self::$variant => $wire,)+
                }
            }

            pub fn parse_str(s: &str) -> Option<Self> {
                match s {
                    $($wire => Some(Self::$variant),)+
                    _ => None,
                }
            }
        }

        impl Serialize for $name {
            fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
                serializer.serialize_str(self.as_str())
            }
        }

        impl<'de> Deserialize<'de> for $name {
            fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
                let s = String::deserialize(deserializer)?;
                Self::parse_str(&s)
                    .ok_or_else(|| serde::de::Error::custom(format!("invalid {}: {s}", stringify!($name))))
            }
        }
    };
}

fn j_str(obj: &Map<String, Value>, key: &str) -> String {
    obj.get(key)
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_string()
}

fn j_bool(obj: &Map<String, Value>, key: &str, default: bool) -> bool {
    obj.get(key).and_then(Value::as_bool).unwrap_or(default)
}

fn j_f64(obj: &Map<String, Value>, key: &str) -> f64 {
    obj.get(key).and_then(Value::as_f64).unwrap_or(0.0)
}

fn j_u64(obj: &Map<String, Value>, key: &str, default: u64) -> u64 {
    obj.get(key).and_then(Value::as_u64).unwrap_or(default)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum EngineStatus {
    #[default]
    Stopped,
    Starting,
    Ready,
    Signin,
    Error,
}
string_enum!(EngineStatus {
    Stopped => "stopped",
    Starting => "starting",
    Ready => "ready",
    Signin => "signin",
    Error => "error",
});

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum RepeatMode {
    #[default]
    None,
    All,
    One,
}
string_enum!(RepeatMode {
    None => "NONE",
    All => "ALL",
    One => "ONE",
});

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum LikeStatus {
    Like,
    Dislike,
    #[default]
    Indifferent,
}
string_enum!(LikeStatus {
    Like => "LIKE",
    Dislike => "DISLIKE",
    Indifferent => "INDIFFERENT",
});

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TransportAction {
    Play,
    Pause,
    Toggle,
    Next,
    Previous,
}
string_enum!(TransportAction {
    Play => "play",
    Pause => "pause",
    Toggle => "toggle",
    Next => "next",
    Previous => "previous",
});

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LibrarySection {
    Playlists,
    Songs,
    Albums,
    Artists,
    History,
}
string_enum!(LibrarySection {
    Playlists => "playlists",
    Songs => "songs",
    Albums => "albums",
    Artists => "artists",
    History => "history",
});

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum QueueAddMode {
    Next,
    End,
}
string_enum!(QueueAddMode {
    Next => "next",
    End => "end",
});

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SearchFilter {
    Songs,
    Videos,
    Albums,
    Artists,
    Playlists,
}
string_enum!(SearchFilter {
    Songs => "songs",
    Videos => "videos",
    Albums => "albums",
    Artists => "artists",
    Playlists => "playlists",
});

#[derive(Debug, Clone, Default)]
pub struct EngineSnapshot {
    pub status: EngineStatus,
    pub error: String,
    pub pid: u32,
    pub version: String,
    pub art_base_url: String,
}

impl Serialize for EngineSnapshot {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        json!({
            "status": self.status,
            "error": self.error,
            "pid": self.pid,
            "version": self.version,
            "artBaseUrl": self.art_base_url,
        })
        .serialize(serializer)
    }
}

#[derive(Debug, Clone, Default)]
pub struct AccountSnapshot {
    pub signed_in: bool,
    pub premium: bool,
    pub name: String,
    pub email: String,
    pub avatar: String,
    pub delegated_session_id: String,
}

impl Serialize for AccountSnapshot {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        json!({
            "signedIn": self.signed_in,
            "premium": self.premium,
            "name": self.name,
            "email": self.email,
            "avatar": self.avatar,
            "delegatedSessionId": self.delegated_session_id,
        })
        .serialize(serializer)
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct AccountChannel {
    pub name: String,
    pub handle: String,
    pub avatar: String,
    pub page_id: String,
    pub selected: bool,
}

impl Serialize for AccountChannel {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        json!({
            "name": self.name,
            "handle": self.handle,
            "avatar": self.avatar,
            "pageId": self.page_id,
            "selected": self.selected,
        })
        .serialize(serializer)
    }
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct TrackRef {
    pub name: String,
    pub id: String,
}

impl TrackRef {
    fn from_obj(obj: &Map<String, Value>) -> Self {
        Self {
            name: j_str(obj, "name"),
            id: j_str(obj, "id"),
        }
    }
}

impl Serialize for TrackRef {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        json!({ "name": self.name, "id": self.id }).serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for TrackRef {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        let obj = Map::<String, Value>::deserialize(deserializer)?;
        Ok(Self::from_obj(&obj))
    }
}

fn default_track_kind() -> String {
    "song".to_string()
}

#[derive(Debug, Clone, PartialEq)]
pub struct Track {
    pub kind: String,
    pub video_id: String,
    pub title: String,
    pub artists: Vec<TrackRef>,
    pub album: Option<TrackRef>,
    pub duration: f64,
    pub thumb: String,
    pub playlist_id: String,
    pub params: String,
    pub like_status: Option<String>,
    pub extra: Map<String, Value>,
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
            extra: Map::new(),
        }
    }
}

impl Serialize for Track {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        let mut map = Map::with_capacity(10 + self.extra.len());
        map.insert("kind".into(), Value::String(self.kind.clone()));
        map.insert("videoId".into(), Value::String(self.video_id.clone()));
        map.insert("title".into(), Value::String(self.title.clone()));
        map.insert(
            "artists".into(),
            Value::Array(
                self.artists
                    .iter()
                    .map(|a| json!({ "name": a.name, "id": a.id }))
                    .collect(),
            ),
        );
        map.insert(
            "album".into(),
            self.album
                .as_ref()
                .map_or(Value::Null, |a| json!({ "name": a.name, "id": a.id })),
        );
        map.insert("duration".into(), json!(self.duration));
        map.insert("thumb".into(), Value::String(self.thumb.clone()));
        map.insert("playlistId".into(), Value::String(self.playlist_id.clone()));
        map.insert("params".into(), Value::String(self.params.clone()));
        if let Some(like) = &self.like_status {
            map.insert("likeStatus".into(), Value::String(like.clone()));
        }
        for (k, v) in &self.extra {
            map.insert(k.clone(), v.clone());
        }
        Value::Object(map).serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for Track {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        let mut obj = Map::<String, Value>::deserialize(deserializer)?;
        let kind = obj
            .remove("kind")
            .and_then(|v| v.as_str().map(str::to_string))
            .unwrap_or_else(default_track_kind);
        let video_id = obj
            .remove("videoId")
            .and_then(|v| v.as_str().map(str::to_string))
            .unwrap_or_default();
        let title = obj
            .remove("title")
            .and_then(|v| v.as_str().map(str::to_string))
            .unwrap_or_default();
        let artists = obj
            .remove("artists")
            .and_then(|v| match v {
                Value::Array(arr) => Some(
                    arr.iter()
                        .filter_map(Value::as_object)
                        .map(TrackRef::from_obj)
                        .collect(),
                ),
                _ => None,
            })
            .unwrap_or_default();
        let album = obj
            .remove("album")
            .and_then(|v| v.as_object().map(TrackRef::from_obj));
        let duration = obj
            .remove("duration")
            .and_then(|v| v.as_f64())
            .unwrap_or(0.0);
        let thumb = obj
            .remove("thumb")
            .and_then(|v| v.as_str().map(str::to_string))
            .unwrap_or_default();
        let playlist_id = obj
            .remove("playlistId")
            .and_then(|v| v.as_str().map(str::to_string))
            .unwrap_or_default();
        let params = obj
            .remove("params")
            .and_then(|v| v.as_str().map(str::to_string))
            .unwrap_or_default();
        let like_status = obj
            .remove("likeStatus")
            .and_then(|v| v.as_str().map(str::to_string));

        Ok(Self {
            kind,
            video_id,
            title,
            artists,
            album,
            duration,
            thumb,
            playlist_id,
            params,
            like_status,
            extra: obj,
        })
    }
}

impl Track {
    pub fn from_value(value: Value) -> Option<Self> {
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

#[derive(Debug, Clone, Default, PartialEq)]
pub struct EqConfig {
    pub enabled: bool,
    pub bands: [f64; 10],
    pub preamp: f64,
    pub loudness: bool,
}

impl Serialize for EqConfig {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        json!({
            "enabled": self.enabled,
            "bands": self.bands.as_slice(),
            "preamp": self.preamp,
            "loudness": self.loudness,
        })
        .serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for EqConfig {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        let obj = Map::<String, Value>::deserialize(deserializer)?;
        let mut bands = [0.0; 10];
        if let Some(arr) = obj.get("bands").and_then(Value::as_array) {
            for (dst, src) in bands.iter_mut().zip(arr.iter()) {
                *dst = src.as_f64().unwrap_or(0.0);
            }
        }
        Ok(Self {
            enabled: j_bool(&obj, "enabled", false),
            bands,
            preamp: j_f64(&obj, "preamp"),
            loudness: j_bool(&obj, "loudness", false),
        })
    }
}

const fn default_offline_max_mb() -> u64 {
    2048
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StartConfig {
    pub start_volume: Option<u8>,
    pub browser: String,
    pub normalize_loudness: bool,
    pub crossfade_secs: u8,
    pub trim_silence: bool,
    pub offline_max_mb: u64,
}

impl Default for StartConfig {
    fn default() -> Self {
        Self {
            start_volume: None,
            browser: String::new(),
            normalize_loudness: true,
            crossfade_secs: 0,
            trim_silence: false,
            offline_max_mb: default_offline_max_mb(),
        }
    }
}

impl<'de> Deserialize<'de> for StartConfig {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        let obj = Map::<String, Value>::deserialize(deserializer)?;
        let start_volume = match obj.get("startVolume") {
            Some(Value::Number(n)) => n.as_u64().map(|v| v.min(100) as u8),
            Some(Value::String(s)) => s.trim().parse::<u8>().ok().map(|v| v.min(100)),
            _ => None,
        };
        let crossfade_secs = j_u64(&obj, "crossfadeSecs", 0).min(u64::from(u8::MAX)) as u8;
        Ok(Self {
            start_volume,
            browser: j_str(&obj, "browser"),
            normalize_loudness: j_bool(&obj, "normalizeLoudness", true),
            crossfade_secs,
            trim_silence: j_bool(&obj, "trimSilence", false),
            offline_max_mb: j_u64(&obj, "offlineMaxMb", default_offline_max_mb()),
        })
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
