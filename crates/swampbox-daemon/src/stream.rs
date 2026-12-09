use std::collections::HashMap;
use std::sync::Arc;
use std::time::{Duration, Instant};

use log::{debug, warn};
use reqwest::header;
use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::{Track, TrackRef};
use tokio::sync::Mutex;
use url::Url;

use crate::auth::CHROME_UA;
use crate::ejs::EjsSolver;
use crate::innertube::InnerTube;

const CACHE_TTL: Duration = Duration::from_mins(30);
const MAX_CACHE_ENTRIES: usize = 128;

#[derive(Debug, Clone)]
pub struct ResolvedStream {
    pub url: String,
    pub user_agent: String,
    pub itag: u32,
    pub mime: String,
    pub duration_secs: f64,
    pub loudness_db: Option<f64>,
    pub title: String,
    pub author: String,
}

impl ResolvedStream {
    pub fn backfill_track(&self, track: &mut Track) {
        if track.title.is_empty() && !self.title.is_empty() {
            track.title.clone_from(&self.title);
        }
        if track.artists.is_empty() && !self.author.is_empty() {
            track.artists.push(TrackRef {
                name: self.author.clone(),
                id: String::new(),
            });
        }
        if track.duration <= 0.0 && self.duration_secs > 0.0 {
            track.duration = self.duration_secs;
        }
    }
}

#[derive(Debug, Clone)]
struct CachedStream {
    stream: ResolvedStream,
    fetched_at: Instant,
}

struct FallbackProfile {
    name: &'static str,
    version: &'static str,
    make: &'static str,
    model: &'static str,
    os: &'static str,
    os_ver: &'static str,
    ua: &'static str,
}

const FALLBACK_PROFILES: &[FallbackProfile] = &[
    FallbackProfile {
        name: "IOS",
        version: "20.10.4",
        make: "Apple",
        model: "iPhone16,2",
        os: "iPhone",
        os_ver: "18.3.0.22D63",
        ua: "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_0 like Mac OS X)",
    },
    FallbackProfile {
        name: "ANDROID_VR",
        version: "1.60.19",
        make: "Oculus",
        model: "Quest 3",
        os: "Android",
        os_ver: "12L",
        ua: "com.google.android.apps.youtube.vr.oculus/1.60.19 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip",
    },
];

/// YouTube Music audio stream resolver:
/// - Primary: authenticated `WEB_REMIX` + official `yt-dlp/ejs` (`n` + `sig` solver) → full Premium
///   Opus (`itag=774`) / AAC (`itag=141`).
/// - Fallback: unauthenticated `IOS` / `ANDROID_VR` direct-URL profiles.
#[derive(Debug, Clone)]
pub struct StreamResolver {
    innertube: InnerTube,
    ejs: EjsSolver,
    cache: Arc<Mutex<HashMap<String, CachedStream>>>,
}

impl StreamResolver {
    pub fn new(innertube: InnerTube, ejs: EjsSolver) -> Self {
        Self {
            innertube,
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

        let mut last_err = String::new();
        let resolved = match self.fetch_web_remix_ejs(video_id).await {
            Ok(s) => Some(s),
            Err(e) => {
                warn!("WEB_REMIX+EJS resolve failed for {video_id}: {e}");
                last_err = e.message;
                let mut found = None;
                for profile in FALLBACK_PROFILES {
                    match self.fetch_from_profile(video_id, profile).await {
                        Ok(s) => {
                            found = Some(s);
                            break;
                        }
                        Err(err) => {
                            warn!(
                                "stream resolve ({}) failed for {video_id}: {err}",
                                profile.name
                            );
                            last_err = err.message;
                        }
                    }
                }
                found
            }
        };

        let Some(stream) = resolved else {
            return Err(SwampboxError::new(
                ErrorCode::AudioFailed,
                if last_err.is_empty() {
                    format!("no playable audio stream for {video_id}")
                } else {
                    last_err
                },
            ));
        };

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
        Ok(stream)
    }

    async fn fetch_web_remix_ejs(&self, video_id: &str) -> Result<ResolvedStream> {
        let cookies = self
            .innertube
            .auth
            .cookie_header_for("music.youtube.com")
            .await;
        let meta = self
            .ejs
            .ensure_player(&self.innertube.http, &cookies)
            .await?;

        let body = json!({
            "videoId": video_id,
            "playbackContext": { "contentPlaybackContext": { "signatureTimestamp": meta.sts } },
            "contentCheckOk": true,
            "racyCheckOk": true
        });
        let val = self
            .innertube
            .call("player", body, 12)
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, e.message))?;
        let best = extract_best_format(&val, "web player", false)?;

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

        let stream = build_resolved_stream(&val, best, final_url.to_string(), CHROME_UA);
        debug!(
            "resolved {video_id} via WEB_REMIX+EJS: itag={} mime={} loudness_db={:?}",
            stream.itag, stream.mime, stream.loudness_db
        );
        Ok(stream)
    }

    async fn fetch_from_profile(
        &self,
        video_id: &str,
        p: &FallbackProfile,
    ) -> Result<ResolvedStream> {
        let body = json!({
            "context": {
                "client": {
                    "clientName": p.name,
                    "clientVersion": p.version,
                    "deviceMake": p.make,
                    "deviceModel": p.model,
                    "osName": p.os,
                    "osVersion": p.os_ver,
                    "hl": "en",
                    "gl": "US"
                }
            },
            "videoId": video_id,
            "contentCheckOk": true,
            "racyCheckOk": true,
        });
        let resp = self
            .innertube
            .http
            .post("https://www.youtube.com/youtubei/v1/player?prettyPrint=false")
            .timeout(Duration::from_secs(12))
            .header(header::USER_AGENT, p.ua)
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
        let best = extract_best_format(&val, "player", true)?;
        let url = best["url"].as_str().unwrap_or("").to_string();

        let stream = build_resolved_stream(&val, best, url, p.ua);
        debug!(
            "resolved {video_id} via {}: itag={} mime={} loudness_db={:?}",
            p.name, stream.itag, stream.mime, stream.loudness_db
        );
        Ok(stream)
    }
}

fn extract_best_format<'a>(val: &'a Value, label: &str, require_direct: bool) -> Result<&'a Value> {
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
    let formats = val
        .pointer("/streamingData/adaptiveFormats")
        .and_then(Value::as_array)
        .ok_or_else(|| SwampboxError::new(ErrorCode::AudioFailed, "missing adaptiveFormats"))?;
    pick_best_audio_format(formats, require_direct)
        .ok_or_else(|| SwampboxError::new(ErrorCode::AudioFailed, "no audio formats"))
}

fn extract_cipher_or_url(fmt: &Value) -> Result<(String, Option<String>, String)> {
    if let Some(u) = fmt["url"].as_str().filter(|u| u.starts_with("https://")) {
        return Ok((u.to_string(), None, "sig".to_string()));
    }
    if let Some(cipher) = fmt["signatureCipher"].as_str() {
        let (mut raw_url, mut sig, mut sp) = (String::new(), None, "sig".to_string());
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
    player: &Value,
    best: &Value,
    url: String,
    user_agent: &str,
) -> ResolvedStream {
    let duration_secs = player
        .pointer("/videoDetails/lengthSeconds")
        .and_then(|v| v.as_str()?.parse::<f64>().ok())
        .or_else(|| {
            best["approxDurationMs"]
                .as_str()?
                .parse::<f64>()
                .ok()
                .map(|ms| ms / 1000.0)
        })
        .unwrap_or(0.0);

    ResolvedStream {
        url,
        user_agent: user_agent.to_string(),
        itag: best["itag"].as_u64().unwrap_or(0) as u32,
        mime: best["mimeType"]
            .as_str()
            .unwrap_or("audio/webm")
            .to_string(),
        duration_secs,
        loudness_db: extract_loudness_db(player, best),
        title: player
            .pointer("/videoDetails/title")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string(),
        author: player
            .pointer("/videoDetails/author")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string(),
    }
}

/// Extract track loudness offset in dB relative to YouTube's target (-14 LUFS).
fn extract_loudness_db(player: &Value, best: &Value) -> Option<f64> {
    best["loudnessDb"]
        .as_f64()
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
                f["url"].as_str().is_some_and(|u| u.starts_with("https://"))
            } else {
                f["url"].is_string() || f["signatureCipher"].is_string()
            };
            has_source
                && f["mimeType"]
                    .as_str()
                    .is_some_and(|m| m.starts_with("audio/"))
        })
        .max_by_key(|f| {
            let bitrate = f["bitrate"].as_u64().unwrap_or(0);
            let bonus = if f["mimeType"].as_str().unwrap_or("").contains("opus") {
                20_000
            } else {
                0
            };
            bitrate.saturating_add(bonus)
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
        assert_eq!(pick_best_audio_format(&formats, true).unwrap()["itag"], 251);
        assert_eq!(
            pick_best_audio_format(&formats, false).unwrap()["itag"],
            774
        );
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
        assert_eq!(extract_loudness_db(&json!({}), &fmt_without), None);
    }
}
