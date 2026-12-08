use serde::{Deserialize, Serialize};
use serde_json::Value;

use crate::error::{ErrorCode, Result, SwampboxError};
use crate::model::{
    ConsentDecision, EqConfig, LibrarySection, LikeStatus, QueueAddMode, RepeatMode, SearchFilter,
    StartConfig, TransportAction,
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

#[derive(Debug, Clone)]
pub enum Command {
    // Bridge-handled commands
    Hello,
    UiAttach,
    BridgeQuit,
    EngineStart {
        browser: Option<String>,
        brave_ad_block: Option<bool>,
    },
    EngineStop,
    EngineRestart {
        browser: Option<String>,
        brave_ad_block: Option<bool>,
    },
    EngineVersion,
    ConsentAnswer {
        decision: ConsentDecision,
    },
    WindowShow,
    WindowHide,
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
    Rules,
    CacheClear,
    ProfileErase,
    StartSet {
        config: StartConfig,
    },
    AudioMove {
        sink: String,
    },

    // Page-delegated commands
    Page {
        op: &'static str,
        args: Value,
        timeout_secs: u64,
        is_user_playback: bool,
        eq_update: Option<EqConfig>,
    },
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
            "engine.start" => Ok(Self::EngineStart {
                browser: opt_str(&obj, "browser", 260)?,
                brave_ad_block: opt_bool(&obj, "braveAdBlock")?,
            }),
            "engine.stop" => Ok(Self::EngineStop),
            "engine.restart" => Ok(Self::EngineRestart {
                browser: opt_str(&obj, "browser", 260)?,
                brave_ad_block: opt_bool(&obj, "braveAdBlock")?,
            }),
            "engine.version" => Ok(Self::EngineVersion),
            "consent.answer" => {
                let decision = parse_enum::<ConsentDecision>(&obj, "decision")?;
                Ok(Self::ConsentAnswer { decision })
            }
            "window.show" => Ok(Self::WindowShow),
            "window.hide" => Ok(Self::WindowHide),
            "signin.begin" => Ok(Self::SigninBegin),
            "signin.cancel" => Ok(Self::SigninCancel),
            "account.switch" => Ok(Self::AccountSwitch),
            "account.list" => Ok(Self::AccountList),
            "account.select" => Ok(Self::AccountSelect {
                page_id: opt_str(&obj, "pageId", 128)?,
            }),
            "signout" => Ok(Self::Signout),
            "art" => {
                let url = req_str(&obj, "url", 2048)?;
                Ok(Self::Art { url })
            }
            "rules" => Ok(Self::Rules),
            "cache.clear" => Ok(Self::CacheClear),
            "profile.erase" => Ok(Self::ProfileErase),
            "start.set" => {
                let config: StartConfig = serde_json::from_value(Value::Object(obj))
                    .map_err(|e| SwampboxError::bad_args(format!("start.set: {e}")))?;
                Ok(Self::StartSet { config })
            }
            "audio.move" => {
                let sink = req_str(&obj, "sink", 256)?;
                if !is_valid_sink_name(&sink) {
                    return Err(SwampboxError::bad_args("invalid sink name"));
                }
                Ok(Self::AudioMove { sink })
            }

            // Page ops
            "state" => Ok(page("state", serde_json::json!({}), 5, false)),
            "transport" => {
                let action = parse_enum::<TransportAction>(&obj, "action")?;
                Ok(page(
                    "transport",
                    serde_json::json!({ "action": action }),
                    15,
                    true,
                ))
            }
            "seek" => {
                let seconds = req_f64(&obj, "seconds", 0.0, 86_400.0)?;
                Ok(page(
                    "seek",
                    serde_json::json!({ "seconds": seconds }),
                    5,
                    true,
                ))
            }
            "volume" => {
                let level = req_i64(&obj, "level", 0, 100)?;
                Ok(page(
                    "volume",
                    serde_json::json!({ "level": level }),
                    5,
                    false,
                ))
            }
            "mute" => {
                let muted = req_bool(&obj, "muted")?;
                Ok(page(
                    "mute",
                    serde_json::json!({ "muted": muted }),
                    5,
                    false,
                ))
            }
            "repeat" => {
                let mode = parse_enum::<RepeatMode>(&obj, "mode")?;
                Ok(page(
                    "repeat",
                    serde_json::json!({ "mode": mode }),
                    5,
                    false,
                ))
            }
            "shuffle" => Ok(page("shuffle", serde_json::json!({}), 5, false)),
            "ad.skip" => Ok(page("ad.skip", serde_json::json!({}), 5, false)),
            "play" => {
                let video_id = opt_video_id(&obj, "videoId")?;
                let playlist_id = opt_list_id(&obj, "playlistId")?;
                let params = opt_str(&obj, "params", 200)?;
                let shuffle = opt_bool(&obj, "shuffle")?;
                if video_id.is_none() && playlist_id.is_none() {
                    return Err(SwampboxError::bad_args(
                        "play requires videoId or playlistId",
                    ));
                }
                let mut out = serde_json::Map::new();
                if let Some(v) = video_id {
                    out.insert("videoId".into(), Value::String(v));
                }
                if let Some(p) = playlist_id {
                    out.insert("playlistId".into(), Value::String(p));
                }
                if let Some(pa) = params {
                    out.insert("params".into(), Value::String(pa));
                }
                if let Some(sh) = shuffle {
                    out.insert("shuffle".into(), Value::Bool(sh));
                }
                Ok(page("play", Value::Object(out), 15, true))
            }
            "radio" => {
                let video_id = opt_video_id(&obj, "videoId")?;
                let playlist_id = opt_list_id(&obj, "playlistId")?;
                let params = opt_str(&obj, "params", 200)?;
                if video_id.is_none() && playlist_id.is_none() {
                    return Err(SwampboxError::bad_args(
                        "radio requires videoId or playlistId",
                    ));
                }
                let mut out = serde_json::Map::new();
                if let Some(v) = video_id {
                    out.insert("videoId".into(), Value::String(v));
                }
                if let Some(p) = playlist_id {
                    out.insert("playlistId".into(), Value::String(p));
                }
                if let Some(pa) = params {
                    out.insert("params".into(), Value::String(pa));
                }
                Ok(page("radio", Value::Object(out), 15, true))
            }
            "search" => {
                let q = req_str(&obj, "q", 200)?;
                let filter = if obj.get("filter").is_some_and(|v| !v.is_null() && v != "") {
                    Some(parse_enum::<SearchFilter>(&obj, "filter")?)
                } else {
                    None
                };
                let mut out = serde_json::Map::new();
                out.insert("q".into(), Value::String(q));
                if let Some(f) = filter {
                    out.insert("filter".into(), serde_json::to_value(f)?);
                }
                Ok(page("search", Value::Object(out), 20, false))
            }
            "suggest" => {
                let q = req_str(&obj, "q", 200)?;
                Ok(page("suggest", serde_json::json!({ "q": q }), 8, false))
            }
            "browse" => {
                let id = req_browse_id(&obj, "id")?;
                let continuation = opt_str(&obj, "continuation", 1024)?;
                let mut out = serde_json::Map::new();
                out.insert("id".into(), Value::String(id));
                if let Some(c) = continuation {
                    out.insert("continuation".into(), Value::String(c));
                }
                Ok(page("browse", Value::Object(out), 20, false))
            }
            "home" => Ok(page("home", serde_json::json!({}), 20, false)),
            "library" => {
                let section = parse_enum::<LibrarySection>(&obj, "section")?;
                Ok(page(
                    "library",
                    serde_json::json!({ "section": section }),
                    45,
                    false,
                ))
            }
            "queue" => Ok(page("queue", serde_json::json!({}), 5, false)),
            "queue.add" => {
                let video_id = opt_video_id(&obj, "videoId")?;
                let playlist_id = opt_list_id(&obj, "playlistId")?;
                if video_id.is_none() && playlist_id.is_none() {
                    return Err(SwampboxError::bad_args(
                        "queue.add requires videoId or playlistId",
                    ));
                }
                let mode = if obj.contains_key("mode") {
                    parse_enum::<QueueAddMode>(&obj, "mode")?
                } else {
                    QueueAddMode::End
                };
                let mut out = serde_json::Map::new();
                if let Some(v) = video_id {
                    out.insert("videoId".into(), Value::String(v));
                }
                if let Some(p) = playlist_id {
                    out.insert("playlistId".into(), Value::String(p));
                }
                out.insert("mode".into(), serde_json::to_value(mode)?);
                Ok(page("queue.add", Value::Object(out), 15, false))
            }
            "queue.move" => {
                let from = req_i64(&obj, "from", 0, 10_000)?;
                let to = req_i64(&obj, "to", 0, 10_000)?;
                Ok(page(
                    "queue.move",
                    serde_json::json!({ "from": from, "to": to }),
                    5,
                    false,
                ))
            }
            "queue.remove" => {
                let index = req_i64(&obj, "index", 0, 10_000)?;
                Ok(page(
                    "queue.remove",
                    serde_json::json!({ "index": index }),
                    5,
                    false,
                ))
            }
            "queue.jump" => {
                let index = req_i64(&obj, "index", 0, 10_000)?;
                Ok(page(
                    "queue.jump",
                    serde_json::json!({ "index": index }),
                    8,
                    true,
                ))
            }
            "queue.more" => Ok(page("queue.more", serde_json::json!({}), 15, false)),
            "like" => {
                let video_id = req_video_id(&obj, "videoId")?;
                let status = parse_enum::<LikeStatus>(&obj, "status")?;
                Ok(page(
                    "like",
                    serde_json::json!({ "videoId": video_id, "status": status }),
                    10,
                    false,
                ))
            }
            "lyrics" => {
                let video_id = req_video_id(&obj, "videoId")?;
                Ok(page(
                    "lyrics",
                    serde_json::json!({ "videoId": video_id }),
                    20,
                    false,
                ))
            }
            "playlist.create" => {
                let title = req_str(&obj, "title", 150)?;
                let mut out = serde_json::Map::new();
                out.insert("title".into(), Value::String(title));
                if let Some(arr) = obj.get("videoIds").and_then(Value::as_array) {
                    if arr.len() > 50 {
                        return Err(SwampboxError::bad_args("too many videoIds"));
                    }
                    let mut validated = Vec::with_capacity(arr.len());
                    for item in arr {
                        let s = item
                            .as_str()
                            .ok_or_else(|| SwampboxError::bad_args("videoIds must be strings"))?;
                        validate_video_id(s)?;
                        validated.push(Value::String(s.to_string()));
                    }
                    if !validated.is_empty() {
                        out.insert("videoIds".into(), Value::Array(validated));
                    }
                }
                Ok(page("playlist.create", Value::Object(out), 15, false))
            }
            "playlist.options" => {
                let video_id = req_video_id(&obj, "videoId")?;
                Ok(page(
                    "playlist.options",
                    serde_json::json!({ "videoId": video_id }),
                    15,
                    false,
                ))
            }
            "playlist.add" => {
                let playlist_id = req_list_id(&obj, "playlistId")?;
                let video_id = req_video_id(&obj, "videoId")?;
                let force = opt_bool(&obj, "force")?.unwrap_or(false);
                Ok(page(
                    "playlist.add",
                    serde_json::json!({
                        "playlistId": playlist_id,
                        "videoId": video_id,
                        "force": force,
                    }),
                    15,
                    false,
                ))
            }
            "eq.set" => {
                let eq = parse_eq_config(&obj)?;
                let args = serde_json::to_value(&eq)?;
                Ok(Self::Page {
                    op: "eq.set",
                    args,
                    timeout_secs: 5,
                    is_user_playback: false,
                    eq_update: Some(eq),
                })
            }
            "account.info" => Ok(page("account.info", serde_json::json!({}), 10, false)),
            _ => Err(SwampboxError::new(
                ErrorCode::UnknownOp,
                format!("unknown op: {op}"),
            )),
        }
    }
}

fn page(op: &'static str, args: Value, timeout_secs: u64, is_user_playback: bool) -> Command {
    Command::Page {
        op,
        args,
        timeout_secs,
        is_user_playback,
        eq_update: None,
    }
}

fn req_str(obj: &serde_json::Map<String, Value>, key: &str, max_len: usize) -> Result<String> {
    let s = obj
        .get(key)
        .and_then(Value::as_str)
        .map(str::trim)
        .filter(|s| !s.is_empty() && s.len() <= max_len)
        .ok_or_else(|| SwampboxError::bad_args(key))?;
    Ok(s.to_string())
}

fn opt_str(
    obj: &serde_json::Map<String, Value>,
    key: &str,
    max_len: usize,
) -> Result<Option<String>> {
    match obj.get(key) {
        None | Some(Value::Null) => Ok(None),
        Some(Value::String(s)) if s.trim().is_empty() => Ok(None),
        Some(Value::String(s)) if s.trim().len() <= max_len => Ok(Some(s.trim().to_string())),
        _ => Err(SwampboxError::bad_args(key)),
    }
}

fn req_bool(obj: &serde_json::Map<String, Value>, key: &str) -> Result<bool> {
    obj.get(key)
        .and_then(Value::as_bool)
        .ok_or_else(|| SwampboxError::bad_args(key))
}

fn opt_bool(obj: &serde_json::Map<String, Value>, key: &str) -> Result<Option<bool>> {
    match obj.get(key) {
        None | Some(Value::Null) => Ok(None),
        Some(Value::Bool(b)) => Ok(Some(*b)),
        _ => Err(SwampboxError::bad_args(key)),
    }
}

fn req_i64(obj: &serde_json::Map<String, Value>, key: &str, lo: i64, hi: i64) -> Result<i64> {
    let val = obj
        .get(key)
        .and_then(|v| v.as_i64().or_else(|| v.as_f64().map(|f| f as i64)))
        .ok_or_else(|| SwampboxError::bad_args(key))?;
    if val < lo || val > hi {
        return Err(SwampboxError::bad_args(key));
    }
    Ok(val)
}

fn req_f64(obj: &serde_json::Map<String, Value>, key: &str, lo: f64, hi: f64) -> Result<f64> {
    let val = obj
        .get(key)
        .and_then(Value::as_f64)
        .filter(|f| f.is_finite())
        .ok_or_else(|| SwampboxError::bad_args(key))?;
    if val < lo || val > hi {
        return Err(SwampboxError::bad_args(key));
    }
    Ok(val)
}

fn parse_enum<T: for<'de> Deserialize<'de>>(
    obj: &serde_json::Map<String, Value>,
    key: &str,
) -> Result<T> {
    let raw = obj
        .get(key)
        .ok_or_else(|| SwampboxError::bad_args(key))?
        .clone();
    serde_json::from_value(raw).map_err(|_| SwampboxError::bad_args(key))
}

pub fn validate_video_id(s: &str) -> Result<()> {
    let valid = (6..=20).contains(&s.len())
        && s.bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-');
    if !valid {
        return Err(SwampboxError::bad_args("videoId"));
    }
    Ok(())
}

pub fn validate_list_id(s: &str) -> Result<()> {
    let valid = (2..=100).contains(&s.len())
        && s.bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-');
    if !valid {
        return Err(SwampboxError::bad_args("playlistId"));
    }
    Ok(())
}

fn req_video_id(obj: &serde_json::Map<String, Value>, key: &str) -> Result<String> {
    let s = req_str(obj, key, 32)?;
    validate_video_id(&s)?;
    Ok(s)
}

fn opt_video_id(obj: &serde_json::Map<String, Value>, key: &str) -> Result<Option<String>> {
    match opt_str(obj, key, 32)? {
        None => Ok(None),
        Some(s) => {
            validate_video_id(&s)?;
            Ok(Some(s))
        }
    }
}

fn req_list_id(obj: &serde_json::Map<String, Value>, key: &str) -> Result<String> {
    let s = req_str(obj, key, 100)?;
    validate_list_id(&s)?;
    Ok(s)
}

fn opt_list_id(obj: &serde_json::Map<String, Value>, key: &str) -> Result<Option<String>> {
    match opt_str(obj, key, 100)? {
        None => Ok(None),
        Some(s) => {
            validate_list_id(&s)?;
            Ok(Some(s))
        }
    }
}

fn req_browse_id(obj: &serde_json::Map<String, Value>, key: &str) -> Result<String> {
    let s = req_str(obj, key, 128)?;
    let valid = s
        .bytes()
        .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-');
    if !valid {
        return Err(SwampboxError::bad_args(key));
    }
    Ok(s)
}

fn is_valid_sink_name(s: &str) -> bool {
    !s.is_empty()
        && s.len() <= 256
        && s.bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'-' | b':'))
}

fn parse_eq_config(obj: &serde_json::Map<String, Value>) -> Result<EqConfig> {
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
        let Command::Page {
            eq_update: Some(eq),
            ..
        } = cmd
        else {
            panic!("expected Page eq.set");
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
}
