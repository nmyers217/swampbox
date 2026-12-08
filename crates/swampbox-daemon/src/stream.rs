use std::collections::HashMap;
use std::sync::Arc;
use std::time::{Duration, Instant};

use reqwest::header;
use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::sync::Mutex;
use tracing::{debug, warn};

const CACHE_TTL: Duration = Duration::from_mins(30);
const MAX_CACHE_ENTRIES: usize = 128;

#[derive(Debug, Clone)]
pub struct ResolvedStream {
    pub video_id: String,
    pub url: String,
    pub user_agent: String,
    pub itag: u32,
    pub bitrate: u64,
    pub mime: String,
    pub duration_secs: f64,
    pub title: String,
    pub author: String,
}

#[derive(Debug, Clone)]
struct CachedStream {
    stream: ResolvedStream,
    fetched_at: Instant,
}

/// Pure-Rust YouTube audio stream resolver (no `yt-dlp`, no `rustypipe`, no Chromium).
/// Tries direct-URL InnerTube player profiles (`IOS`, then `ANDROID_VR`) and caches results.
#[derive(Debug, Clone)]
pub struct StreamResolver {
    http: reqwest::Client,
    cache: Arc<Mutex<HashMap<String, CachedStream>>>,
}

struct ClientProfile {
    label: &'static str,
    user_agent: &'static str,
    client_json: fn() -> Value,
}

fn ios_client() -> Value {
    json!({
        "clientName": "IOS",
        "clientVersion": "20.10.4",
        "deviceMake": "Apple",
        "deviceModel": "iPhone16,2",
        "osName": "iPhone",
        "osVersion": "18.3.0.22D63",
        "hl": "en",
        "gl": "US"
    })
}

fn android_vr_client() -> Value {
    json!({
        "clientName": "ANDROID_VR",
        "clientVersion": "1.60.19",
        "deviceMake": "Oculus",
        "deviceModel": "Quest 3",
        "osName": "Android",
        "osVersion": "12L",
        "hl": "en",
        "gl": "US"
    })
}

const PROFILES: &[ClientProfile] = &[
    ClientProfile {
        label: "IOS",
        user_agent: "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_0 like Mac OS X)",
        client_json: ios_client,
    },
    ClientProfile {
        label: "ANDROID_VR",
        user_agent: "com.google.android.apps.youtube.vr.oculus/1.60.19 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip",
        client_json: android_vr_client,
    },
];

impl StreamResolver {
    pub fn new(http: reqwest::Client) -> Self {
        Self {
            http,
            cache: Arc::new(Mutex::new(HashMap::new())),
        }
    }

    pub async fn invalidate(&self, video_id: &str) {
        self.cache.lock().await.remove(video_id);
    }

    pub async fn clear_cache(&self) {
        self.cache.lock().await.clear();
    }

    pub async fn resolve(&self, video_id: &str) -> Result<ResolvedStream> {
        {
            let guard = self.cache.lock().await;
            if let Some(entry) = guard.get(video_id)
                && entry.fetched_at.elapsed() < CACHE_TTL
            {
                return Ok(entry.stream.clone());
            }
        }

        let mut last_err = String::new();
        for profile in PROFILES {
            match self.fetch_from_profile(video_id, profile).await {
                Ok(stream) => {
                    let mut guard = self.cache.lock().await;
                    if guard.len() >= MAX_CACHE_ENTRIES {
                        guard.retain(|_, v| v.fetched_at.elapsed() < CACHE_TTL);
                        if guard.len() >= MAX_CACHE_ENTRIES {
                            guard.clear();
                        }
                    }
                    guard.insert(
                        video_id.to_string(),
                        CachedStream {
                            stream: stream.clone(),
                            fetched_at: Instant::now(),
                        },
                    );
                    return Ok(stream);
                }
                Err(e) => {
                    warn!(
                        "stream resolve ({}) failed for {video_id}: {e}",
                        profile.label
                    );
                    last_err = e.message();
                }
            }
        }

        Err(SwampboxError::new(
            ErrorCode::AudioFailed,
            if last_err.is_empty() {
                format!("no playable audio stream for {video_id}")
            } else {
                last_err
            },
        ))
    }

    async fn fetch_from_profile(
        &self,
        video_id: &str,
        profile: &ClientProfile,
    ) -> Result<ResolvedStream> {
        let body = json!({
            "context": { "client": (profile.client_json)() },
            "videoId": video_id,
            "contentCheckOk": true,
            "racyCheckOk": true,
        });

        let resp = self
            .http
            .post("https://www.youtube.com/youtubei/v1/player?prettyPrint=false")
            .timeout(Duration::from_secs(12))
            .header(header::USER_AGENT, profile.user_agent)
            .header(header::CONTENT_TYPE, "application/json")
            .json(&body)
            .send()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("player http: {e}")))?;

        if !resp.status().is_success() {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("player HTTP {}", resp.status().as_u16()),
            ));
        }

        let val: Value = resp
            .json()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("player json: {e}")))?;

        let status = val
            .pointer("/playabilityStatus/status")
            .and_then(Value::as_str)
            .unwrap_or("UNKNOWN");
        if status != "OK" {
            let reason = val
                .pointer("/playabilityStatus/reason")
                .and_then(Value::as_str)
                .unwrap_or(status);
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("unplayable ({status}): {reason}"),
            ));
        }

        let formats = val
            .pointer("/streamingData/adaptiveFormats")
            .and_then(Value::as_array)
            .ok_or_else(|| SwampboxError::new(ErrorCode::AudioFailed, "missing adaptiveFormats"))?;

        let best = pick_best_audio_format(formats)
            .ok_or_else(|| SwampboxError::new(ErrorCode::AudioFailed, "no direct audio URL"))?;

        let url = best
            .get("url")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let itag = best.get("itag").and_then(Value::as_u64).unwrap_or(0) as u32;
        let bitrate = best.get("bitrate").and_then(Value::as_u64).unwrap_or(0);
        let mime = best
            .get("mimeType")
            .and_then(Value::as_str)
            .unwrap_or("audio/webm")
            .to_string();
        let duration_secs = val
            .pointer("/videoDetails/lengthSeconds")
            .and_then(|v| v.as_str()?.parse::<f64>().ok())
            .or_else(|| {
                best.get("approxDurationMs")
                    .and_then(|v| v.as_str()?.parse::<f64>().ok())
                    .map(|ms| ms / 1000.0)
            })
            .unwrap_or(0.0);
        let title = val
            .pointer("/videoDetails/title")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let author = val
            .pointer("/videoDetails/author")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();

        debug!(
            "resolved {video_id} via {}: itag={itag} bitrate={bitrate} mime={mime}",
            profile.label
        );

        Ok(ResolvedStream {
            video_id: video_id.to_string(),
            url,
            user_agent: profile.user_agent.to_string(),
            itag,
            bitrate,
            mime,
            duration_secs,
            title,
            author,
        })
    }
}

/// Prefer high-bitrate Opus (`251`, `774`) or AAC (`141`, `140`) with a direct `url`.
fn pick_best_audio_format(formats: &[Value]) -> Option<&Value> {
    formats
        .iter()
        .filter(|f| {
            f.get("url")
                .and_then(Value::as_str)
                .is_some_and(|u| u.starts_with("https://"))
                && f.get("mimeType")
                    .and_then(Value::as_str)
                    .is_some_and(|m| m.starts_with("audio/"))
        })
        .max_by_key(|f| {
            let bitrate = f.get("bitrate").and_then(Value::as_u64).unwrap_or(0);
            let mime = f.get("mimeType").and_then(Value::as_str).unwrap_or("");
            // Prefer Opus slightly over AAC at similar bitrates for better quality/efficiency.
            let codec_bonus: u64 = if mime.contains("opus") { 20_000 } else { 0 };
            bitrate.saturating_add(codec_bonus)
        })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn prefers_highest_bitrate_opus_with_direct_url() {
        let formats = vec![
            json!({"itag": 140, "bitrate": 130_000, "mimeType": "audio/mp4; codecs=\"mp4a.40.2\"", "url": "https://example.com/aac"}),
            json!({"itag": 251, "bitrate": 135_000, "mimeType": "audio/webm; codecs=\"opus\"", "url": "https://example.com/opus"}),
            json!({"itag": 251, "bitrate": 256_000, "mimeType": "audio/webm; codecs=\"opus\""}),
        ];
        let best = pick_best_audio_format(&formats).unwrap();
        assert_eq!(best.get("itag").and_then(Value::as_u64), Some(251));
        assert_eq!(
            best.get("url").and_then(Value::as_str),
            Some("https://example.com/opus")
        );
    }
}
