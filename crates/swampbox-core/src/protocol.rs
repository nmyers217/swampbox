use serde::{Deserialize, Serialize};
use serde_json::Value;

use crate::error::{ErrorCode, Result, SwampboxError};
use crate::model::{
    EqConfig, LibrarySection, LikeStatus, QueueAddMode, RepeatMode, SearchFilter, StartConfig,
    Track, TransportAction,
};

pub const MAX_RPC_LINE_BYTES: usize = 1 << 20;

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct RpcRequest {
    pub id: u64,
    pub op: String,
    #[serde(default)]
    pub args: Value,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(untagged)]
pub enum RpcResponse {
    Ok {
        id: u64,
        ok: bool,
        data: Value,
    },
    Err {
        id: u64,
        ok: bool,
        error: String,
        message: String,
    },
}

impl RpcResponse {
    pub fn ok(id: u64, data: Value) -> Self {
        Self::Ok { id, ok: true, data }
    }

    pub fn err(id: u64, err: &SwampboxError) -> Self {
        Self::Err {
            id,
            ok: false,
            error: err.code().as_str().to_string(),
            message: err.message(),
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ServerEvent {
    pub event: String,
    pub data: Value,
}

impl ServerEvent {
    pub fn new(event: impl Into<String>, data: Value) -> Self {
        Self {
            event: event.into(),
            data,
        }
    }
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PlayArgs {
    #[serde(default)]
    pub video_id: Option<String>,
    #[serde(default)]
    pub playlist_id: Option<String>,
    #[serde(default)]
    pub params: Option<String>,
    #[serde(default)]
    pub shuffle: bool,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct QueueAddArgs {
    #[serde(default)]
    pub video_id: Option<String>,
    #[serde(default)]
    pub playlist_id: Option<String>,
    #[serde(default = "default_queue_mode")]
    pub mode: QueueAddMode,
}

fn default_queue_mode() -> QueueAddMode {
    QueueAddMode::End
}

#[derive(Debug, Clone)]
pub struct OfflinePinArgs {
    pub video_id: Option<String>,
    pub track: Option<Track>,
    pub collection_id: Option<String>,
    pub kind: Option<String>,
    pub title: Option<String>,
    pub subtitle: Option<String>,
    pub thumb: Option<String>,
    pub playlist_id: Option<String>,
    pub tracks: Vec<Track>,
}

#[derive(Debug, Clone)]
pub struct OfflineUnpinArgs {
    pub video_id: Option<String>,
    pub collection_id: Option<String>,
}

#[derive(Debug, Clone)]
pub struct OfflinePlayArgs {
    pub collection_id: Option<String>,
    pub video_id: Option<String>,
    pub shuffle: bool,
}

#[derive(Debug, Clone)]
pub enum Command {
    Hello,
    UiAttach,
    BridgeQuit,
    EngineStart,
    EngineStop,
    EngineRestart,
    EngineVersion,
    SigninBegin,
    SigninCancel,
    AccountSwitch,
    AccountList,
    AccountSelect {
        page_id: Option<String>,
    },
    Signout,
    Art {
        url: String,
    },
    CacheClear,
    ProfileErase,
    StartSet {
        config: StartConfig,
    },
    AudioMove {
        sink: String,
    },
    VisualizerSubscribe {
        enabled: bool,
    },

    // Playback & InnerTube commands
    State,
    Transport {
        action: TransportAction,
    },
    Seek {
        seconds: f64,
    },
    Volume {
        level: u8,
    },
    Mute {
        muted: bool,
    },
    Repeat {
        mode: RepeatMode,
    },
    Shuffle,
    Play {
        args: PlayArgs,
        is_radio: bool,
    },
    Search {
        q: String,
        filter: Option<SearchFilter>,
        continuation: Option<String>,
    },
    Suggest {
        q: String,
    },
    Browse {
        id: String,
        continuation: Option<String>,
    },
    Home,
    Library {
        section: LibrarySection,
    },
    Queue,
    QueueAdd(QueueAddArgs),
    QueueMove {
        from: usize,
        to: usize,
    },
    QueueRemove {
        index: usize,
    },
    QueueJump {
        index: usize,
    },
    QueueMore,
    Like {
        video_id: String,
        status: LikeStatus,
    },
    Lyrics {
        video_id: String,
    },
    PlaylistCreate {
        title: String,
        video_ids: Vec<String>,
    },
    PlaylistOptions {
        video_id: String,
    },
    PlaylistAdd {
        playlist_id: String,
        video_id: String,
        force: bool,
    },
    EqSet {
        eq: EqConfig,
    },
    AccountInfo,
    OfflineStatus,
    OfflinePin(Box<OfflinePinArgs>),
    OfflineUnpin(OfflineUnpinArgs),
    OfflinePlay(OfflinePlayArgs),
    OfflineClear,
}

impl Command {
    pub fn parse(op: &str, raw_args: &Value) -> Result<Self> {
        let obj = match raw_args {
            Value::Null => serde_json::Map::new(),
            Value::Object(map) => map.clone(),
            _ => return Err(SwampboxError::bad_args("args must be an object")),
        };

        match op {
            "hello" => Ok(Self::Hello),
            "ui.attach" => Ok(Self::UiAttach),
            "bridge.quit" => Ok(Self::BridgeQuit),
            "engine.start" => Ok(Self::EngineStart),
            "engine.stop" => Ok(Self::EngineStop),
            "engine.restart" => Ok(Self::EngineRestart),
            "engine.version" => Ok(Self::EngineVersion),
            "signin.begin" => Ok(Self::SigninBegin),
            "signin.cancel" => Ok(Self::SigninCancel),
            "account.switch" => Ok(Self::AccountSwitch),
            "account.list" => Ok(Self::AccountList),
            "account.select" => Ok(Self::AccountSelect {
                page_id: opt_str(&obj, "pageId", 128)?,
            }),
            "signout" => Ok(Self::Signout),
            "art" => Ok(Self::Art {
                url: req_str(&obj, "url", 2048)?,
            }),
            "cache.clear" => Ok(Self::CacheClear),
            "profile.erase" => Ok(Self::ProfileErase),
            "start.set" => Ok(Self::StartSet {
                config: serde_json::from_value(Value::Object(obj))
                    .map_err(|e| SwampboxError::bad_args(format!("start.set: {e}")))?,
            }),
            "audio.move" => {
                let sink = req_str(&obj, "sink", 256)?;
                if !sink
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'-' | b':'))
                {
                    return Err(SwampboxError::bad_args("invalid sink name"));
                }
                Ok(Self::AudioMove { sink })
            }
            "visualizer.subscribe" => Ok(Self::VisualizerSubscribe {
                enabled: opt_bool(&obj, "enabled")?.unwrap_or(true),
            }),

            "state" => Ok(Self::State),
            "transport" => Ok(Self::Transport {
                action: parse_enum(&obj, "action")?,
            }),
            "seek" => Ok(Self::Seek {
                seconds: req_f64(&obj, "seconds", 0.0, 86_400.0)?,
            }),
            "volume" => Ok(Self::Volume {
                level: req_usize(&obj, "level", 100)? as u8,
            }),
            "mute" => Ok(Self::Mute {
                muted: obj
                    .get("muted")
                    .and_then(Value::as_bool)
                    .ok_or_else(|| SwampboxError::bad_args("muted"))?,
            }),
            "repeat" => Ok(Self::Repeat {
                mode: parse_enum(&obj, "mode")?,
            }),
            "shuffle" => Ok(Self::Shuffle),
            "play" | "radio" => {
                let video_id = opt_id(&obj, "videoId", validate_video_id)?;
                let playlist_id = opt_id(&obj, "playlistId", validate_list_id)?;
                if video_id.is_none() && playlist_id.is_none() {
                    return Err(SwampboxError::bad_args(format!(
                        "{op} requires videoId or playlistId"
                    )));
                }
                Ok(Self::Play {
                    args: PlayArgs {
                        video_id,
                        playlist_id,
                        params: opt_str(&obj, "params", 200)?,
                        shuffle: opt_bool(&obj, "shuffle")?.unwrap_or(false),
                    },
                    is_radio: op == "radio",
                })
            }
            "search" => {
                let continuation = opt_str(&obj, "continuation", 1024)?;
                let q = if continuation.is_some() {
                    opt_str(&obj, "q", 200)?.unwrap_or_default()
                } else {
                    req_str(&obj, "q", 200)?
                };
                let filter = if obj.get("filter").is_some_and(|v| !v.is_null() && v != "") {
                    Some(parse_enum(&obj, "filter")?)
                } else {
                    None
                };
                Ok(Self::Search {
                    q,
                    filter,
                    continuation,
                })
            }
            "suggest" => Ok(Self::Suggest {
                q: req_str(&obj, "q", 200)?,
            }),
            "browse" => Ok(Self::Browse {
                id: req_id(&obj, "id", validate_browse_id)?,
                continuation: opt_str(&obj, "continuation", 1024)?,
            }),
            "home" => Ok(Self::Home),
            "library" => Ok(Self::Library {
                section: parse_enum(&obj, "section")?,
            }),
            "queue" => Ok(Self::Queue),
            "queue.add" => {
                let video_id = opt_id(&obj, "videoId", validate_video_id)?;
                let playlist_id = opt_id(&obj, "playlistId", validate_list_id)?;
                if video_id.is_none() && playlist_id.is_none() {
                    return Err(SwampboxError::bad_args(
                        "queue.add requires videoId or playlistId",
                    ));
                }
                let mode = if obj.contains_key("mode") {
                    parse_enum(&obj, "mode")?
                } else {
                    QueueAddMode::End
                };
                Ok(Self::QueueAdd(QueueAddArgs {
                    video_id,
                    playlist_id,
                    mode,
                }))
            }
            "queue.move" => Ok(Self::QueueMove {
                from: req_usize(&obj, "from", 10_000)?,
                to: req_usize(&obj, "to", 10_000)?,
            }),
            "queue.remove" => Ok(Self::QueueRemove {
                index: req_usize(&obj, "index", 10_000)?,
            }),
            "queue.jump" => Ok(Self::QueueJump {
                index: req_usize(&obj, "index", 10_000)?,
            }),
            "queue.more" => Ok(Self::QueueMore),
            "like" => Ok(Self::Like {
                video_id: req_id(&obj, "videoId", validate_video_id)?,
                status: parse_enum(&obj, "status")?,
            }),
            "lyrics" => Ok(Self::Lyrics {
                video_id: req_id(&obj, "videoId", validate_video_id)?,
            }),
            "playlist.create" => {
                let title = req_str(&obj, "title", 150)?;
                let mut video_ids = Vec::new();
                if let Some(arr) = obj.get("videoIds").and_then(Value::as_array) {
                    if arr.len() > 50 {
                        return Err(SwampboxError::bad_args("too many videoIds"));
                    }
                    for item in arr {
                        let s = item
                            .as_str()
                            .ok_or_else(|| SwampboxError::bad_args("videoIds must be strings"))?;
                        validate_video_id(s)?;
                        video_ids.push(s.to_string());
                    }
                }
                Ok(Self::PlaylistCreate { title, video_ids })
            }
            "playlist.options" => Ok(Self::PlaylistOptions {
                video_id: req_id(&obj, "videoId", validate_video_id)?,
            }),
            "playlist.add" => Ok(Self::PlaylistAdd {
                playlist_id: req_id(&obj, "playlistId", validate_list_id)?,
                video_id: req_id(&obj, "videoId", validate_video_id)?,
                force: opt_bool(&obj, "force")?.unwrap_or(false),
            }),
            "eq.set" => Ok(Self::EqSet {
                eq: parse_eq_config(&obj)?,
            }),
            "account.info" => Ok(Self::AccountInfo),
            "offline.status" => Ok(Self::OfflineStatus),
            "offline.pin" => {
                let video_id = opt_id(&obj, "videoId", validate_video_id)?;
                let collection_id = opt_id(&obj, "collectionId", validate_browse_id)?;
                if video_id.is_none() && collection_id.is_none() {
                    return Err(SwampboxError::bad_args(
                        "offline.pin requires videoId or collectionId",
                    ));
                }
                let track = obj
                    .get("track")
                    .filter(|v| !v.is_null())
                    .cloned()
                    .and_then(Track::from_value);
                let mut tracks = Vec::new();
                if let Some(arr) = obj.get("tracks").and_then(Value::as_array) {
                    if arr.len() > 2000 {
                        return Err(SwampboxError::bad_args("too many tracks"));
                    }
                    for item in arr {
                        if let Some(t) = Track::from_value(item.clone()) {
                            tracks.push(t);
                        }
                    }
                }
                Ok(Self::OfflinePin(Box::new(OfflinePinArgs {
                    video_id,
                    track,
                    collection_id,
                    kind: opt_str(&obj, "kind", 32)?,
                    title: opt_str(&obj, "title", 256)?,
                    subtitle: opt_str(&obj, "subtitle", 256)?,
                    thumb: opt_str(&obj, "thumb", 2048)?,
                    playlist_id: opt_id(&obj, "playlistId", validate_list_id)?,
                    tracks,
                })))
            }
            "offline.unpin" => {
                let video_id = opt_id(&obj, "videoId", validate_video_id)?;
                let collection_id = opt_id(&obj, "collectionId", validate_browse_id)?;
                if video_id.is_none() && collection_id.is_none() {
                    return Err(SwampboxError::bad_args(
                        "offline.unpin requires videoId or collectionId",
                    ));
                }
                Ok(Self::OfflineUnpin(OfflineUnpinArgs {
                    video_id,
                    collection_id,
                }))
            }
            "offline.play" => Ok(Self::OfflinePlay(OfflinePlayArgs {
                collection_id: opt_id(&obj, "collectionId", validate_browse_id)?,
                video_id: opt_id(&obj, "videoId", validate_video_id)?,
                shuffle: opt_bool(&obj, "shuffle")?.unwrap_or(false),
            })),
            "offline.clear" => Ok(Self::OfflineClear),
            _ => Err(SwampboxError::new(
                ErrorCode::UnknownOp,
                format!("unknown op: {op}"),
            )),
        }
    }
}

type JsonObj = serde_json::Map<String, Value>;

fn req_str(obj: &JsonObj, key: &str, max_len: usize) -> Result<String> {
    obj.get(key)
        .and_then(Value::as_str)
        .map(str::trim)
        .filter(|s| !s.is_empty() && s.len() <= max_len)
        .map(String::from)
        .ok_or_else(|| SwampboxError::bad_args(key))
}

fn opt_str(obj: &JsonObj, key: &str, max_len: usize) -> Result<Option<String>> {
    match obj.get(key) {
        None | Some(Value::Null) => Ok(None),
        Some(Value::String(s)) if s.trim().is_empty() => Ok(None),
        Some(Value::String(s)) if s.trim().len() <= max_len => Ok(Some(s.trim().to_string())),
        _ => Err(SwampboxError::bad_args(key)),
    }
}

fn opt_bool(obj: &JsonObj, key: &str) -> Result<Option<bool>> {
    match obj.get(key) {
        None | Some(Value::Null) => Ok(None),
        Some(Value::Bool(b)) => Ok(Some(*b)),
        _ => Err(SwampboxError::bad_args(key)),
    }
}

fn req_usize(obj: &JsonObj, key: &str, max: usize) -> Result<usize> {
    let val = obj
        .get(key)
        .and_then(|v| v.as_i64().or_else(|| v.as_f64().map(|f| f as i64)))
        .ok_or_else(|| SwampboxError::bad_args(key))?;
    usize::try_from(val)
        .ok()
        .filter(|&v| v <= max)
        .ok_or_else(|| SwampboxError::bad_args(key))
}

fn req_f64(obj: &JsonObj, key: &str, lo: f64, hi: f64) -> Result<f64> {
    obj.get(key)
        .and_then(Value::as_f64)
        .filter(|f| f.is_finite() && *f >= lo && *f <= hi)
        .ok_or_else(|| SwampboxError::bad_args(key))
}

fn parse_enum<T: for<'de> Deserialize<'de>>(obj: &JsonObj, key: &str) -> Result<T> {
    let raw = obj
        .get(key)
        .ok_or_else(|| SwampboxError::bad_args(key))?
        .clone();
    serde_json::from_value(raw).map_err(|_| SwampboxError::bad_args(key))
}

fn is_id_chars(s: &str) -> bool {
    s.bytes()
        .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
}

pub fn validate_video_id(s: &str) -> Result<()> {
    if !(6..=20).contains(&s.len()) || !is_id_chars(s) {
        return Err(SwampboxError::bad_args("videoId"));
    }
    Ok(())
}

pub fn validate_list_id(s: &str) -> Result<()> {
    if !(2..=100).contains(&s.len()) || !is_id_chars(s) {
        return Err(SwampboxError::bad_args("playlistId"));
    }
    Ok(())
}

fn validate_browse_id(s: &str) -> Result<()> {
    if s.is_empty() || s.len() > 128 || !is_id_chars(s) {
        return Err(SwampboxError::bad_args("id"));
    }
    Ok(())
}

fn req_id(obj: &JsonObj, key: &str, check: fn(&str) -> Result<()>) -> Result<String> {
    let s = req_str(obj, key, 128)?;
    check(&s)?;
    Ok(s)
}

fn opt_id(obj: &JsonObj, key: &str, check: fn(&str) -> Result<()>) -> Result<Option<String>> {
    match opt_str(obj, key, 128)? {
        None => Ok(None),
        Some(s) => {
            check(&s)?;
            Ok(Some(s))
        }
    }
}

fn parse_eq_config(obj: &JsonObj) -> Result<EqConfig> {
    let enabled = opt_bool(obj, "enabled")?.unwrap_or(false);
    let loudness = opt_bool(obj, "loudness")?.unwrap_or(false);
    let preamp = obj
        .get("preamp")
        .and_then(Value::as_f64)
        .filter(|f| f.is_finite())
        .unwrap_or(0.0)
        .clamp(-12.0, 12.0);

    let mut bands = [0.0; 10];
    if let Some(arr) = obj.get("bands").and_then(Value::as_array) {
        if arr.len() != 10 {
            return Err(SwampboxError::bad_args("bands must have 10 items"));
        }
        for (slot, item) in bands.iter_mut().zip(arr.iter()) {
            let v = item
                .as_f64()
                .filter(|f| f.is_finite())
                .ok_or_else(|| SwampboxError::bad_args("bands"))?;
            *slot = v.clamp(-12.0, 12.0);
        }
    }
    Ok(EqConfig {
        enabled,
        bands,
        preamp,
        loudness,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn validates_play_and_rejects_bad_ids() {
        assert!(
            Command::parse(
                "play",
                &json!({"videoId": "dQw4w9WgXcQ", "playlistId": "LM"})
            )
            .is_ok()
        );
        assert!(Command::parse("play", &json!({})).is_err());
        assert!(Command::parse("play", &json!({"videoId": "../etc/passwd"})).is_err());
    }

    #[test]
    fn clamps_eq_bands_and_preamp() {
        let cmd = Command::parse(
            "eq.set",
            &json!({
                "enabled": true,
                "preamp": 99.0,
                "loudness": true,
                "bands": [-50, 0, 1, 2, 3, 4, 5, 6, 7, 50]
            }),
        )
        .unwrap();
        let Command::EqSet { eq } = cmd else {
            panic!("expected EqSet");
        };
        assert_eq!(eq.preamp, 12.0);
        assert_eq!(eq.bands[0], -12.0);
        assert_eq!(eq.bands[9], 12.0);
    }

    #[test]
    fn validates_audio_move_sink() {
        assert!(
            Command::parse(
                "audio.move",
                &json!({"sink": "alsa_output.pci-0000_01_00.1.hdmi-stereo"})
            )
            .is_ok()
        );
        assert!(Command::parse("audio.move", &json!({"sink": "bad; rm -rf /"})).is_err());
    }

    #[test]
    fn parses_visualizer_subscribe() {
        assert!(matches!(
            Command::parse("visualizer.subscribe", &json!({"enabled": true})).unwrap(),
            Command::VisualizerSubscribe { enabled: true }
        ));
        assert!(matches!(
            Command::parse("visualizer.subscribe", &json!({"enabled": false})).unwrap(),
            Command::VisualizerSubscribe { enabled: false }
        ));
        assert!(matches!(
            Command::parse("visualizer.subscribe", &json!({})).unwrap(),
            Command::VisualizerSubscribe { enabled: true }
        ));
    }

    #[test]
    fn parses_offline_commands() {
        assert!(matches!(
            Command::parse("offline.status", &json!({})).unwrap(),
            Command::OfflineStatus
        ));
        assert!(matches!(
            Command::parse("offline.clear", &json!({})).unwrap(),
            Command::OfflineClear
        ));
        assert!(Command::parse("offline.pin", &json!({})).is_err());
        assert!(Command::parse("offline.pin", &json!({"videoId": "dQw4w9WgXcQ"})).is_ok());
        assert!(
            Command::parse(
                "offline.pin",
                &json!({"collectionId": "liked", "kind": "liked", "title": "Liked Songs"})
            )
            .is_ok()
        );
        assert!(Command::parse("offline.unpin", &json!({})).is_err());
        assert!(Command::parse("offline.unpin", &json!({"collectionId": "VLPL123"})).is_ok());
        assert!(
            Command::parse(
                "offline.play",
                &json!({"collectionId": "liked", "shuffle": true})
            )
            .is_ok()
        );
    }
}
