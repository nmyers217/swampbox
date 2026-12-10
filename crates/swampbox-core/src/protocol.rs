use serde::{Deserialize, Deserializer, Serialize, Serializer};
use serde_json::{Map, Value, json};

use crate::error::{Result, SwampboxError};
use crate::model::EqConfig;

pub const MAX_RPC_LINE_BYTES: usize = 1 << 20;
pub const VIDEO_ID: (usize, usize) = (6, 20);
pub const LIST_ID: (usize, usize) = (2, 100);
pub const BROWSE_ID: (usize, usize) = (1, 128);

pub type JsonObj = Map<String, Value>;

#[derive(Debug, Clone)]
pub struct RpcRequest {
    pub id: u64,
    pub op: String,
    pub args: Value,
}

impl<'de> Deserialize<'de> for RpcRequest {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> std::result::Result<Self, D::Error> {
        let mut obj = Map::<String, Value>::deserialize(deserializer)?;
        let id = obj
            .get("id")
            .and_then(Value::as_u64)
            .ok_or_else(|| serde::de::Error::missing_field("id"))?;
        let op = obj
            .remove("op")
            .and_then(|v| match v {
                Value::String(s) => Some(s),
                _ => None,
            })
            .ok_or_else(|| serde::de::Error::missing_field("op"))?;
        let args = obj.remove("args").unwrap_or(Value::Null);
        Ok(Self { id, op, args })
    }
}

pub fn rpc_ok(id: u64, data: Value) -> Value {
    let mut map = JsonObj::with_capacity(3);
    map.insert("id".into(), Value::from(id));
    map.insert("ok".into(), Value::Bool(true));
    map.insert("data".into(), data);
    Value::Object(map)
}

pub fn rpc_err(id: u64, err: &SwampboxError) -> Value {
    json!({
        "id": id,
        "ok": false,
        "error": err.code().as_str(),
        "message": err.message(),
    })
}

#[derive(Debug, Clone)]
pub struct ServerEvent {
    pub event: String,
    pub data: Value,
}

impl Serialize for ServerEvent {
    fn serialize<S: Serializer>(&self, serializer: S) -> std::result::Result<S::Ok, S::Error> {
        json!({ "event": self.event, "data": self.data }).serialize(serializer)
    }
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

pub fn validate_id(s: &str, (min, max): (usize, usize), field: &str) -> Result<()> {
    ((min..=max).contains(&s.len())
        && s.bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-'))
    .then_some(())
    .ok_or_else(|| SwampboxError::bad_args(field))
}

pub fn req_id(obj: &JsonObj, key: &str, range: (usize, usize)) -> Result<String> {
    let s = req_str(obj, key, range.1)?;
    validate_id(&s, range, key)?;
    Ok(s)
}

pub fn opt_id(obj: &JsonObj, key: &str, range: (usize, usize)) -> Result<Option<String>> {
    match opt_str(obj, key, range.1)? {
        None => Ok(None),
        Some(s) => {
            validate_id(&s, range, key)?;
            Ok(Some(s))
        }
    }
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

pub fn parse_eq_config(obj: &JsonObj) -> Result<EqConfig> {
    let mut eq = EqConfig::deserialize(Value::Object(obj.clone()))
        .map_err(|_| SwampboxError::bad_args("eq"))?;
    eq.preamp = eq.preamp.clamp(-12.0, 12.0);
    for b in &mut eq.bands {
        *b = b.clamp(-12.0, 12.0);
    }
    Ok(eq)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    #[test]
    fn validates_ids_and_sinks() {
        assert!(validate_id("dQw4w9WgXcQ", VIDEO_ID, "videoId").is_ok());
        assert!(validate_id("../etc/passwd", VIDEO_ID, "videoId").is_err());
        assert!(validate_id("LM", LIST_ID, "playlistId").is_ok());
        assert!(validate_id("VLPL123", BROWSE_ID, "id").is_ok());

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
