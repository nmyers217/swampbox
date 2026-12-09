use serde::{Deserialize, Serialize};
use serde_json::{Map, Value};

use crate::error::{Result, SwampboxError};
use crate::model::EqConfig;

pub const MAX_RPC_LINE_BYTES: usize = 1 << 20;

pub type JsonObj = Map<String, Value>;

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

pub fn as_obj<'a>(raw: &'a Value, empty: &'a JsonObj) -> Result<&'a JsonObj> {
    match raw {
        Value::Null => Ok(empty),
        Value::Object(map) => Ok(map),
        _ => Err(SwampboxError::bad_args("args must be an object")),
    }
}

pub fn req_str(obj: &JsonObj, key: &str, max_len: usize) -> Result<String> {
    obj.get(key)
        .and_then(Value::as_str)
        .map(str::trim)
        .filter(|s| !s.is_empty() && s.len() <= max_len)
        .map(String::from)
        .ok_or_else(|| SwampboxError::bad_args(key))
}

pub fn opt_str(obj: &JsonObj, key: &str, max_len: usize) -> Result<Option<String>> {
    match obj.get(key) {
        None | Some(Value::Null) => Ok(None),
        Some(Value::String(s)) if s.trim().is_empty() => Ok(None),
        Some(Value::String(s)) if s.trim().len() <= max_len => Ok(Some(s.trim().to_string())),
        _ => Err(SwampboxError::bad_args(key)),
    }
}

pub fn req_bool(obj: &JsonObj, key: &str) -> Result<bool> {
    obj.get(key)
        .and_then(Value::as_bool)
        .ok_or_else(|| SwampboxError::bad_args(key))
}

pub fn opt_bool(obj: &JsonObj, key: &str) -> Result<Option<bool>> {
    match obj.get(key) {
        None | Some(Value::Null) => Ok(None),
        Some(Value::Bool(b)) => Ok(Some(*b)),
        _ => Err(SwampboxError::bad_args(key)),
    }
}

pub fn req_usize(obj: &JsonObj, key: &str, max: usize) -> Result<usize> {
    obj.get(key)
        .and_then(|v| v.as_i64().or_else(|| v.as_f64().map(|f| f as i64)))
        .and_then(|v| usize::try_from(v).ok())
        .filter(|&v| v <= max)
        .ok_or_else(|| SwampboxError::bad_args(key))
}

pub fn req_f64(obj: &JsonObj, key: &str, lo: f64, hi: f64) -> Result<f64> {
    obj.get(key)
        .and_then(Value::as_f64)
        .filter(|f| f.is_finite() && *f >= lo && *f <= hi)
        .ok_or_else(|| SwampboxError::bad_args(key))
}

pub fn parse_enum<T: for<'de> Deserialize<'de>>(obj: &JsonObj, key: &str) -> Result<T> {
    let raw = obj.get(key).ok_or_else(|| SwampboxError::bad_args(key))?;
    T::deserialize(raw).map_err(|_| SwampboxError::bad_args(key))
}

fn is_id_chars(s: &str) -> bool {
    s.bytes()
        .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
}

pub fn validate_video_id(s: &str) -> Result<()> {
    ((6..=20).contains(&s.len()) && is_id_chars(s))
        .then_some(())
        .ok_or_else(|| SwampboxError::bad_args("videoId"))
}

pub fn validate_list_id(s: &str) -> Result<()> {
    ((2..=100).contains(&s.len()) && is_id_chars(s))
        .then_some(())
        .ok_or_else(|| SwampboxError::bad_args("playlistId"))
}

pub fn validate_browse_id(s: &str) -> Result<()> {
    (!s.is_empty() && s.len() <= 128 && is_id_chars(s))
        .then_some(())
        .ok_or_else(|| SwampboxError::bad_args("id"))
}

pub fn validate_sink(obj: &JsonObj) -> Result<String> {
    let sink = req_str(obj, "sink", 256)?;
    if !sink
        .bytes()
        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'-' | b':'))
    {
        return Err(SwampboxError::bad_args("invalid sink name"));
    }
    Ok(sink)
}

pub fn req_id(obj: &JsonObj, key: &str, check: fn(&str) -> Result<()>) -> Result<String> {
    let s = req_str(obj, key, 128)?;
    check(&s)?;
    Ok(s)
}

pub fn opt_id(obj: &JsonObj, key: &str, check: fn(&str) -> Result<()>) -> Result<Option<String>> {
    match opt_str(obj, key, 128)? {
        None => Ok(None),
        Some(s) => {
            check(&s)?;
            Ok(Some(s))
        }
    }
}

pub fn parse_eq_config(obj: &JsonObj) -> Result<EqConfig> {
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
    fn validates_ids_and_sinks() {
        assert!(validate_video_id("dQw4w9WgXcQ").is_ok());
        assert!(validate_video_id("../etc/passwd").is_err());
        assert!(validate_list_id("LM").is_ok());
        assert!(validate_browse_id("VLPL123").is_ok());

        let ok_sink = json!({"sink": "alsa_output.pci-0000_01_00.1.hdmi-stereo"});
        assert!(validate_sink(ok_sink.as_object().unwrap()).is_ok());
        let bad_sink = json!({"sink": "bad; rm -rf /"});
        assert!(validate_sink(bad_sink.as_object().unwrap()).is_err());
    }

    #[test]
    fn clamps_eq_bands_and_preamp() {
        let raw = json!({"enabled": true, "preamp": 99.0, "loudness": true, "bands": [-50, 0, 1, 2, 3, 4, 5, 6, 7, 50]});
        let eq = parse_eq_config(raw.as_object().unwrap()).unwrap();
        assert_eq!(eq.preamp, 12.0);
        assert_eq!(eq.bands[0], -12.0);
        assert_eq!(eq.bands[9], 12.0);
    }
}
