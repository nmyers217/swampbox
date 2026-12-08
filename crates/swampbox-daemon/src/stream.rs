use std::collections::HashMap;
use std::sync::Arc;
use std::time::{Duration, Instant};

use reqwest::header;
use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::sync::Mutex;
use tracing::{debug, warn};
use url::Url;

use crate::auth::{AuthStore, CHROME_UA, YTM_ORIGIN};
use crate::ejs::EjsSolver;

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
    pub loudness_db: Option<f64>,
    pub title: String,
    pub author: String,
}

#[derive(Debug, Clone)]
struct CachedStream {
    stream: ResolvedStream,
    fetched_at: Instant,
}

/// YouTube Music audio stream resolver:
/// - Primary: authenticated `WEB_REMIX` + official `yt-dlp/ejs` (`n` + `sig` solver) → full Premium
///   Opus (`itag=774`) / AAC (`itag=141`), ~200–250 ms, zero 403s, zero Python.
/// - Fallback: unauthenticated `IOS` / `ANDROID_VR` direct-URL profiles.
#[derive(Debug, Clone)]
pub struct StreamResolver {
    http: reqwest::Client,
    auth: AuthStore,
    ejs: EjsSolver,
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

const FALLBACK_PROFILES: &[ClientProfile] = &[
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
    pub fn new(http: reqwest::Client, auth: AuthStore, ejs: EjsSolver) -> Self {
        Self {
            http,
            auth,
            ejs,
            cache: Arc::new(Mutex::new(HashMap::new())),
        }
    }

    pub async fn invalidate(&self, video_id: &str) {
        self.cache.lock().await.remove(video_id);
    }

    pub async fn clear_cache(&self) {
        self.cache.lock().await.clear();
        self.ejs.invalidate().await;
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

        // Primary path: authenticated WEB_REMIX + yt-dlp/ejs solver (gives full Premium Opus/AAC)
        let mut last_err = match self.fetch_web_remix_ejs(video_id).await {
            Ok(stream) => {
                self.insert_cache(video_id, &stream).await;
                return Ok(stream);
            }
            Err(e) => {
                warn!("WEB_REMIX+EJS resolve failed for {video_id}: {e}");
                e.message()
            }
        };

        // Fallback path: unauthenticated direct-URL profiles
        for profile in FALLBACK_PROFILES {
            match self.fetch_from_profile(video_id, profile).await {
                Ok(stream) => {
                    self.insert_cache(video_id, &stream).await;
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

    async fn insert_cache(&self, video_id: &str, stream: &ResolvedStream) {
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
    }

    async fn send_player_request(
        &self,
        req: reqwest::RequestBuilder,
        body: &Value,
        label: &str,
    ) -> Result<Value> {
        let resp = req.json(body).send().await.map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("{label} http: {e}"))
        })?;
        if !resp.status().is_success() {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("{label} HTTP {}", resp.status().as_u16()),
            ));
        }
        let val: Value = resp.json().await.map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("{label} json: {e}"))
        })?;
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
                format!("{label} unplayable ({status}): {reason}"),
            ));
        }
        Ok(val)
    }

    async fn fetch_web_remix_ejs(&self, video_id: &str) -> Result<ResolvedStream> {
        let cookies = self.auth.cookie_header_for("music.youtube.com").await;
        let meta = self.ejs.ensure_player(&self.http, &cookies).await?;

        let mut req = self
            .http
            .post(format!("{YTM_ORIGIN}/youtubei/v1/player?prettyPrint=false"))
            .timeout(Duration::from_secs(12))
            .header(header::USER_AGENT, CHROME_UA)
            .header(header::CONTENT_TYPE, "application/json")
            .header(header::ORIGIN, YTM_ORIGIN)
            .header(header::REFERER, format!("{YTM_ORIGIN}/"));

        if !cookies.is_empty() {
            req = req.header(header::COOKIE, &cookies);
        }
        if let Some(auth_hdr) = self.auth.sapisidhash(YTM_ORIGIN).await {
            req = req
                .header(header::AUTHORIZATION, auth_hdr)
                .header("X-Goog-AuthUser", self.auth.auth_user().await);
            if let Some(page_id) = self.auth.page_id().await {
                req = req.header("X-Goog-PageId", page_id);
            }
        }

        let body = json!({
            "context": {
                "client": {
                    "clientName": "WEB_REMIX",
                    "clientVersion": "1.20250401.01.00",
                    "hl": "en",
                    "gl": "US"
                }
            },
            "videoId": video_id,
            "playbackContext": { "contentPlaybackContext": { "signatureTimestamp": meta.sts } },
            "contentCheckOk": true,
            "racyCheckOk": true
        });

        let val = self.send_player_request(req, &body, "web player").await?;
        let formats = val
            .pointer("/streamingData/adaptiveFormats")
            .and_then(Value::as_array)
            .ok_or_else(|| SwampboxError::new(ErrorCode::AudioFailed, "missing adaptiveFormats"))?;
        let best = pick_best_audio_format(formats, false)
            .ok_or_else(|| SwampboxError::new(ErrorCode::AudioFailed, "no audio formats"))?;

        let (raw_url, sig_val, sp_name) = extract_cipher_or_url(best)?;
        let mut final_url = Url::parse(&raw_url).map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("invalid stream url: {e}"))
        })?;
        let n_val = final_url
            .query_pairs()
            .find(|(k, _)| k == "n")
            .map(|(_, v)| v.into_owned());

        let (solved_n, solved_sig) = self
            .ejs
            .solve(&meta, n_val.as_deref(), sig_val.as_deref())
            .await?;

        if let Some(new_n) = solved_n {
            let pairs: Vec<(String, String)> = final_url
                .query_pairs()
                .map(|(k, v)| {
                    if k == "n" {
                        (k.into_owned(), new_n.clone())
                    } else {
                        (k.into_owned(), v.into_owned())
                    }
                })
                .collect();
            final_url.query_pairs_mut().clear().extend_pairs(pairs);
        }
        if let Some(new_sig) = solved_sig {
            final_url.query_pairs_mut().append_pair(&sp_name, &new_sig);
        }

        let stream = build_resolved_stream(video_id, &val, best, final_url.to_string(), CHROME_UA);
        debug!(
            "resolved {video_id} via WEB_REMIX+EJS: itag={} bitrate={} mime={} loudness_db={:?}",
            stream.itag, stream.bitrate, stream.mime, stream.loudness_db
        );
        Ok(stream)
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
        let req = self
            .http
            .post("https://www.youtube.com/youtubei/v1/player?prettyPrint=false")
            .timeout(Duration::from_secs(12))
            .header(header::USER_AGENT, profile.user_agent)
            .header(header::CONTENT_TYPE, "application/json");

        let val = self.send_player_request(req, &body, "player").await?;
        let formats = val
            .pointer("/streamingData/adaptiveFormats")
            .and_then(Value::as_array)
            .ok_or_else(|| SwampboxError::new(ErrorCode::AudioFailed, "missing adaptiveFormats"))?;
        let best = pick_best_audio_format(formats, true)
            .ok_or_else(|| SwampboxError::new(ErrorCode::AudioFailed, "no direct audio URL"))?;
        let url = best
            .get("url")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();

        let stream = build_resolved_stream(video_id, &val, best, url, profile.user_agent);
        debug!(
            "resolved {video_id} via {}: itag={} bitrate={} mime={} loudness_db={:?}",
            profile.label, stream.itag, stream.bitrate, stream.mime, stream.loudness_db
        );
        Ok(stream)
    }
}

fn extract_cipher_or_url(fmt: &Value) -> Result<(String, Option<String>, String)> {
    if let Some(u) = fmt
        .get("url")
        .and_then(Value::as_str)
        .filter(|u| u.starts_with("https://"))
    {
        return Ok((u.to_string(), None, "sig".to_string()));
    }
    if let Some(cipher) = fmt.get("signatureCipher").and_then(Value::as_str) {
        let mut raw_url = String::new();
        let mut sig = None;
        let mut sp = "sig".to_string();
        for (k, v) in url::form_urlencoded::parse(cipher.as_bytes()) {
            match k.as_ref() {
                "url" => raw_url = v.into_owned(),
                "s" => sig = Some(v.into_owned()),
                "sp" => sp = v.into_owned(),
                _ => {}
            }
        }
        if raw_url.starts_with("https://") {
            return Ok((raw_url, sig, sp));
        }
    }
    Err(SwampboxError::new(
        ErrorCode::AudioFailed,
        "format missing url and signatureCipher",
    ))
}

fn build_resolved_stream(
    video_id: &str,
    player: &Value,
    best: &Value,
    url: String,
    user_agent: &str,
) -> ResolvedStream {
    let itag = best.get("itag").and_then(Value::as_u64).unwrap_or(0) as u32;
    let bitrate = best.get("bitrate").and_then(Value::as_u64).unwrap_or(0);
    let mime = best
        .get("mimeType")
        .and_then(Value::as_str)
        .unwrap_or("audio/webm")
        .to_string();
    let duration_secs = player
        .pointer("/videoDetails/lengthSeconds")
        .and_then(|v| v.as_str()?.parse::<f64>().ok())
        .or_else(|| {
            best.get("approxDurationMs")
                .and_then(|v| v.as_str()?.parse::<f64>().ok())
                .map(|ms| ms / 1000.0)
        })
        .unwrap_or(0.0);
    let loudness_db = extract_loudness_db(player, best);
    let title = player
        .pointer("/videoDetails/title")
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_string();
    let author = player
        .pointer("/videoDetails/author")
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_string();

    ResolvedStream {
        video_id: video_id.to_string(),
        url,
        user_agent: user_agent.to_string(),
        itag,
        bitrate,
        mime,
        duration_secs,
        loudness_db,
        title,
        author,
    }
}

/// Extract track loudness offset in dB relative to YouTube's target (-14 LUFS).
/// Positive values indicate tracks louder than target (requiring attenuation);
/// negative values indicate quieter tracks.
fn extract_loudness_db(player: &Value, best: &Value) -> Option<f64> {
    best.get("loudnessDb")
        .and_then(Value::as_f64)
        .or_else(|| {
            player
                .pointer("/playerConfig/audioConfig/loudnessDb")
                .and_then(Value::as_f64)
        })
        .or_else(|| {
            let abs = player
                .pointer("/playerConfig/audioConfig/trackAbsoluteLoudnessLkfs")
                .or_else(|| player.pointer("/playerConfig/audioConfig/perceptualLoudnessDb"))
                .and_then(Value::as_f64)?;
            let target = player
                .pointer("/playerConfig/audioConfig/loudnessTargetLkfs")
                .and_then(Value::as_f64)
                .unwrap_or(-14.0);
            Some(abs - target)
        })
        .filter(|v| v.is_finite())
}

/// Prefer high-bitrate Opus (`774`, `251`) or Premium AAC (`141`, `140`).
fn pick_best_audio_format(formats: &[Value], require_direct_url: bool) -> Option<&Value> {
    formats
        .iter()
        .filter(|f| {
            let has_source = if require_direct_url {
                f.get("url")
                    .and_then(Value::as_str)
                    .is_some_and(|u| u.starts_with("https://"))
            } else {
                f.get("url").and_then(Value::as_str).is_some()
                    || f.get("signatureCipher").and_then(Value::as_str).is_some()
            };
            has_source
                && f.get("mimeType")
                    .and_then(Value::as_str)
                    .is_some_and(|m| m.starts_with("audio/"))
        })
        .max_by_key(|f| {
            let bitrate = f.get("bitrate").and_then(Value::as_u64).unwrap_or(0);
            let mime = f.get("mimeType").and_then(Value::as_str).unwrap_or("");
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
            json!({"itag": 774, "bitrate": 395_000, "mimeType": "audio/webm; codecs=\"opus\"", "signatureCipher": "s=abc&sp=sig&url=https%3A%2F%2Fexample.com%2Fprem"}),
        ];
        let direct = pick_best_audio_format(&formats, true).unwrap();
        assert_eq!(direct.get("itag").and_then(Value::as_u64), Some(251));

        let with_cipher = pick_best_audio_format(&formats, false).unwrap();
        assert_eq!(with_cipher.get("itag").and_then(Value::as_u64), Some(774));
    }

    #[test]
    fn extracts_loudness_db_from_format_then_audio_config_then_lkfs() {
        let player_with_both = json!({
            "playerConfig": {
                "audioConfig": {
                    "loudnessDb": 2.5,
                    "trackAbsoluteLoudnessLkfs": -11.5,
                    "loudnessTargetLkfs": -14.0
                }
            }
        });
        let fmt_with_loudness = json!({"itag": 251, "loudnessDb": 2.1});
        assert!(
            (extract_loudness_db(&player_with_both, &fmt_with_loudness).unwrap() - 2.1).abs()
                < 1e-6
        );

        let fmt_without = json!({"itag": 251});
        assert!((extract_loudness_db(&player_with_both, &fmt_without).unwrap() - 2.5).abs() < 1e-6);

        let ios_player = json!({
            "playerConfig": {
                "audioConfig": {
                    "perceptualLoudnessDb": -21.73,
                    "trackAbsoluteLoudnessLkfs": -21.73,
                    "loudnessTargetLkfs": -14
                }
            }
        });
        assert!((extract_loudness_db(&ios_player, &fmt_without).unwrap() - (-7.73)).abs() < 1e-6);

        let empty = json!({});
        assert_eq!(extract_loudness_db(&empty, &fmt_without), None);
    }
}
