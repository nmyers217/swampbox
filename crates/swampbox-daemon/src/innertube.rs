use std::time::Duration;

use reqwest::header;
use serde_json::{Map, Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tracing::debug;

use crate::auth::{AuthStore, CHROME_UA, YTM_ORIGIN};

const WEB_REMIX_VERSION: &str = "1.20250401.01.00";
const ANDROID_MUSIC_VERSION: &str = "7.29.52";

#[derive(Debug, Clone)]
pub struct InnerTube {
    http: reqwest::Client,
    auth: AuthStore,
}

impl InnerTube {
    pub fn new(http: reqwest::Client, auth: AuthStore) -> Self {
        Self { http, auth }
    }

    pub fn auth(&self) -> &AuthStore {
        &self.auth
    }

    pub fn http(&self) -> &reqwest::Client {
        &self.http
    }

    /// Perform a `WEB_REMIX` InnerTube POST to `https://music.youtube.com/youtubei/v1/<endpoint>`.
    pub async fn call(&self, endpoint: &str, body: Value, timeout_secs: u64) -> Result<Value> {
        self.call_inner(endpoint, body, false, timeout_secs).await
    }

    /// Perform an unauthenticated `ANDROID_MUSIC` InnerTube POST (used for timed lyrics).
    pub async fn call_mobile(
        &self,
        endpoint: &str,
        body: Value,
        timeout_secs: u64,
    ) -> Result<Value> {
        self.call_inner(endpoint, body, true, timeout_secs).await
    }

    async fn call_inner(
        &self,
        endpoint: &str,
        body: Value,
        mobile: bool,
        timeout_secs: u64,
    ) -> Result<Value> {
        let mut payload = match body {
            Value::Object(map) => map,
            _ => Map::new(),
        };

        let context = if mobile {
            json!({
                "client": {
                    "clientName": "ANDROID_MUSIC",
                    "clientVersion": ANDROID_MUSIC_VERSION,
                    "hl": "en",
                    "gl": "US"
                },
                "user": {}
            })
        } else {
            let mut client = json!({
                "clientName": "WEB_REMIX",
                "clientVersion": WEB_REMIX_VERSION,
                "hl": "en",
                "gl": "US"
            });
            if let Some(visitor) = self.auth.visitor_data().await
                && let Some(obj) = client.as_object_mut()
            {
                obj.insert("visitorData".to_string(), Value::String(visitor));
            }
            json!({
                "client": client,
                "user": {}
            })
        };
        payload.insert("context".to_string(), context);

        let url = format!("{YTM_ORIGIN}/youtubei/v1/{endpoint}?prettyPrint=false");
        let mut req = self
            .http
            .post(&url)
            .timeout(Duration::from_secs(timeout_secs))
            .header(header::CONTENT_TYPE, "application/json");

        if !mobile {
            req = req
                .header(header::USER_AGENT, CHROME_UA)
                .header(header::ORIGIN, YTM_ORIGIN)
                .header(header::REFERER, format!("{YTM_ORIGIN}/"))
                .header("X-Origin", YTM_ORIGIN)
                .header("X-Youtube-Client-Name", "67")
                .header("X-Youtube-Client-Version", WEB_REMIX_VERSION);

            if let Some(visitor) = self.auth.visitor_data().await {
                req = req.header("X-Goog-Visitor-Id", visitor);
            }

            let cookies = self.auth.cookie_header_for("music.youtube.com").await;
            if !cookies.is_empty() {
                req = req.header(header::COOKIE, cookies);
            }
            if let Some(auth_hdr) = self.auth.sapisidhash(YTM_ORIGIN).await {
                req = req
                    .header(header::AUTHORIZATION, auth_hdr)
                    .header("X-Goog-AuthUser", self.auth.auth_user().await);
                if let Some(page_id) = self.auth.page_id().await {
                    req = req.header("X-Goog-PageId", page_id);
                }
            }
        }

        let resp = req
            .json(&Value::Object(payload))
            .send()
            .await
            .map_err(|e| {
                if e.is_timeout() {
                    SwampboxError::new(
                        ErrorCode::Timeout,
                        format!("InnerTube {endpoint} timed out"),
                    )
                } else {
                    SwampboxError::new(ErrorCode::PageError, format!("InnerTube {endpoint}: {e}"))
                }
            })?;

        let status = resp.status();
        if !mobile {
            self.auth
                .merge_set_cookies(".youtube.com", resp.headers())
                .await;
        }

        if !status.is_success() {
            debug!("InnerTube {endpoint} returned HTTP {status}");
            return Err(SwampboxError::new(
                ErrorCode::PageError,
                format!("InnerTube HTTP {}", status.as_u16()),
            ));
        }

        let val: Value = resp.json().await.map_err(|e| {
            SwampboxError::new(
                ErrorCode::PageError,
                format!("InnerTube {endpoint} json: {e}"),
            )
        })?;

        if !mobile
            && let Some(v) = val
                .pointer("/responseContext/visitorData")
                .and_then(Value::as_str)
            && !v.is_empty()
        {
            self.auth.set_visitor_data(v.to_string()).await;
        }

        Ok(val)
    }

    /// Fetch the Google/YouTube Brand Account switcher list (`GET /getAccountSwitcherEndpoint`).
    pub async fn get_account_switcher(&self, timeout_secs: u64) -> Result<Value> {
        let mut req = self
            .http
            .get(format!("{YTM_ORIGIN}/getAccountSwitcherEndpoint"))
            .timeout(Duration::from_secs(timeout_secs))
            .header(header::USER_AGENT, CHROME_UA)
            .header(header::ORIGIN, YTM_ORIGIN)
            .header(header::REFERER, format!("{YTM_ORIGIN}/"));

        let cookies = self.auth.cookie_header_for("music.youtube.com").await;
        if !cookies.is_empty() {
            req = req.header(header::COOKIE, cookies);
        }
        if let Some(auth_hdr) = self.auth.sapisidhash(YTM_ORIGIN).await {
            req = req
                .header(header::AUTHORIZATION, auth_hdr)
                .header("X-Goog-AuthUser", self.auth.auth_user().await);
        }

        let resp = req.send().await.map_err(|e| {
            SwampboxError::new(
                ErrorCode::PageError,
                format!("getAccountSwitcherEndpoint: {e}"),
            )
        })?;
        if !resp.status().is_success() {
            return Err(SwampboxError::new(
                ErrorCode::PageError,
                format!("getAccountSwitcherEndpoint HTTP {}", resp.status().as_u16()),
            ));
        }
        let raw = resp.text().await.map_err(|e| {
            SwampboxError::new(
                ErrorCode::PageError,
                format!("getAccountSwitcherEndpoint body: {e}"),
            )
        })?;
        let cleaned = raw
            .strip_prefix(")]}'")
            .map_or(raw.as_str(), str::trim_start);
        serde_json::from_str(cleaned).map_err(|e| {
            SwampboxError::new(
                ErrorCode::PageError,
                format!("getAccountSwitcherEndpoint json: {e}"),
            )
        })
    }
}
