use std::time::Duration;

use log::debug;
use serde_json::{Map, Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};

use crate::auth::{AuthStore, YTM_ORIGIN};
use crate::http::HttpClient;

const WEB_REMIX_VERSION: &str = "1.20250401.01.00";
const ANDROID_MUSIC_VERSION: &str = "7.29.52";

#[derive(Debug, Clone)]
pub struct InnerTube {
    pub(crate) http: HttpClient,
    pub(crate) auth: AuthStore,
}

impl InnerTube {
    pub fn new(http: HttpClient, auth: AuthStore) -> Self {
        Self { http, auth }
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

        let (client_name, client_version) = if mobile {
            ("ANDROID_MUSIC", ANDROID_MUSIC_VERSION)
        } else {
            ("WEB_REMIX", WEB_REMIX_VERSION)
        };
        let visitor = if mobile {
            None
        } else {
            self.auth.visitor_data().await
        };
        let mut client = json!({
            "clientName": client_name,
            "clientVersion": client_version,
            "hl": "en",
            "gl": "US"
        });
        if let (Some(v), Some(obj)) = (&visitor, client.as_object_mut()) {
            obj.insert("visitorData".to_string(), Value::String(v.clone()));
        }
        payload.insert(
            "context".to_string(),
            json!({ "client": client, "user": {} }),
        );

        let url = format!("{YTM_ORIGIN}/youtubei/v1/{endpoint}?prettyPrint=false");
        let mut req = self
            .http
            .post(&url)
            .timeout(Duration::from_secs(timeout_secs))
            .header("Content-Type", "application/json");

        if !mobile {
            req = self
                .auth
                .apply_ytm_headers(req, true)
                .await
                .header("X-Origin", YTM_ORIGIN)
                .header("X-Youtube-Client-Name", "67")
                .header("X-Youtube-Client-Version", WEB_REMIX_VERSION);
            if let Some(v) = visitor {
                req = req.header("X-Goog-Visitor-Id", v);
            }
        }

        let resp = req
            .json(&Value::Object(payload))
            .map_err(|e| {
                SwampboxError::new(ErrorCode::PageError, format!("InnerTube {endpoint}: {e}"))
            })?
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

        let status = resp.status;
        if !mobile {
            self.auth.merge_set_cookies(".youtube.com", &resp).await;
        }
        if !resp.is_success() {
            debug!("InnerTube {endpoint} returned HTTP {status}");
            return Err(SwampboxError::new(
                ErrorCode::PageError,
                format!("InnerTube HTTP {status}"),
            ));
        }

        let val: Value = resp.json().map_err(|e| {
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
        let err = |msg: String| SwampboxError::new(ErrorCode::PageError, msg);
        let req = self
            .auth
            .apply_ytm_headers(
                self.http
                    .get(format!("{YTM_ORIGIN}/getAccountSwitcherEndpoint"))
                    .timeout(Duration::from_secs(timeout_secs)),
                false,
            )
            .await;

        let resp = req
            .send()
            .await
            .map_err(|e| err(format!("getAccountSwitcherEndpoint: {e}")))?;
        if !resp.is_success() {
            return Err(err(format!(
                "getAccountSwitcherEndpoint HTTP {}",
                resp.status
            )));
        }
        let raw = resp
            .text()
            .map_err(|e| err(format!("getAccountSwitcherEndpoint body: {e}")))?;
        let cleaned = raw
            .strip_prefix(")]}'")
            .map_or(raw.as_str(), str::trim_start);
        serde_json::from_str(cleaned)
            .map_err(|e| err(format!("getAccountSwitcherEndpoint json: {e}")))
    }
}
