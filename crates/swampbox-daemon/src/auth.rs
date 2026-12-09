use std::collections::BTreeMap;
use std::fs;
use std::os::fd::FromRawFd;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use log::{debug, info, warn};
use reqwest::header::{self, HeaderMap};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::process::Command;
use tokio::sync::{RwLock, oneshot};

pub const YTM_ORIGIN: &str = "https://music.youtube.com";
const GOOGLE_SIGNIN_URL: &str = "https://accounts.google.com/ServiceLogin?service=youtube&uilel=3&passive=true&continue=https%3A%2F%2Fmusic.youtube.com%2F";
pub const CHROME_UA: &str = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36";

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct SavedCookie {
    pub name: String,
    pub value: String,
    pub domain: String,
    #[serde(default = "default_path")]
    pub path: String,
    #[serde(default = "default_true")]
    pub secure: bool,
}

fn default_path() -> String {
    "/".to_string()
}

fn default_true() -> bool {
    true
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
pub struct SavedSession {
    #[serde(default)]
    pub cookies: Vec<SavedCookie>,
    #[serde(default)]
    pub page_id: Option<String>,
    #[serde(default = "default_auth_user")]
    pub auth_user: String,
    #[serde(default)]
    pub visitor_data: Option<String>,
}

fn default_auth_user() -> String {
    "0".to_string()
}

/// Thread-safe, disk-persisted isolated cookie jar & Brand Account session state.
#[derive(Debug, Clone)]
pub struct AuthStore {
    path: PathBuf,
    inner: Arc<RwLock<SavedSession>>,
}

impl AuthStore {
    pub fn load(path: PathBuf) -> Self {
        let session = fs::read_to_string(&path)
            .ok()
            .and_then(|raw| serde_json::from_str::<SavedSession>(&raw).ok())
            .unwrap_or_default();
        Self {
            path,
            inner: Arc::new(RwLock::new(session)),
        }
    }

    pub async fn is_signed_in(&self) -> bool {
        let guard = self.inner.read().await;
        find_sapisid(&guard.cookies).is_some()
    }

    pub async fn page_id(&self) -> Option<String> {
        self.inner.read().await.page_id.clone()
    }

    pub async fn auth_user(&self) -> String {
        let guard = self.inner.read().await;
        if guard.auth_user.is_empty() {
            "0".to_string()
        } else {
            guard.auth_user.clone()
        }
    }

    pub async fn visitor_data(&self) -> Option<String> {
        self.inner.read().await.visitor_data.clone()
    }

    pub async fn set_visitor_data(&self, visitor: String) {
        if visitor.is_empty() {
            return;
        }
        let mut guard = self.inner.write().await;
        if guard.visitor_data.as_deref() != Some(visitor.as_str()) {
            guard.visitor_data = Some(visitor);
            let snapshot = guard.clone();
            drop(guard);
            let _ = swampbox_core::write_json_0600(&self.path, &snapshot, true);
        }
    }

    pub async fn set_page_id(&self, page_id: Option<String>) -> Result<()> {
        let cleaned = page_id
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty());
        let snapshot = {
            let mut guard = self.inner.write().await;
            guard.page_id = cleaned;
            guard.clone()
        };
        swampbox_core::write_json_0600(&self.path, &snapshot, true)?;
        Ok(())
    }

    pub async fn replace_session(&self, session: SavedSession) -> Result<()> {
        swampbox_core::write_json_0600(&self.path, &session, true)?;
        *self.inner.write().await = session;
        Ok(())
    }

    pub async fn clear(&self) -> Result<()> {
        *self.inner.write().await = SavedSession::default();
        if self.path.exists() {
            fs::remove_file(&self.path)?;
        }
        Ok(())
    }

    pub async fn cookie_header_for(&self, host: &str) -> String {
        let guard = self.inner.read().await;
        build_cookie_header(&guard.cookies, host)
    }

    pub async fn sapisidhash(&self, origin: &str) -> Option<String> {
        let guard = self.inner.read().await;
        let sapisid = find_sapisid(&guard.cookies)?;
        Some(compute_sapisidhash(sapisid, origin, unix_now_secs()))
    }

    /// Merge `Set-Cookie` headers from a response into the jar and persist if changed.
    pub async fn merge_set_cookies(&self, default_domain: &str, headers: &HeaderMap) -> usize {
        let mut updates = Vec::new();
        for val in headers.get_all(header::SET_COOKIE) {
            if let Ok(raw) = val.to_str()
                && let Some(parsed) = parse_set_cookie(raw, default_domain)
            {
                updates.push(parsed);
            }
        }
        if updates.is_empty() {
            return 0;
        }
        let count = updates.len();
        let snapshot = {
            let mut guard = self.inner.write().await;
            for upd in updates {
                if let Some(existing) = guard
                    .cookies
                    .iter_mut()
                    .find(|c| c.name == upd.name && domains_equivalent(&c.domain, &upd.domain))
                {
                    existing.value = upd.value;
                    existing.path = upd.path;
                    existing.secure = upd.secure;
                } else {
                    guard.cookies.push(upd);
                }
            }
            guard.clone()
        };
        if let Err(e) = swampbox_core::write_json_0600(&self.path, &snapshot, true) {
            warn!("failed to persist updated session cookies: {e}");
        }
        count
    }

    /// Attach standard YouTube Music browser headers, cookies, SAPISIDHASH, AuthUser, and optional PageId.
    pub async fn apply_ytm_headers(
        &self,
        mut req: reqwest::RequestBuilder,
        include_page_id: bool,
    ) -> reqwest::RequestBuilder {
        req = req
            .header(header::USER_AGENT, CHROME_UA)
            .header(header::ORIGIN, YTM_ORIGIN)
            .header(header::REFERER, format!("{YTM_ORIGIN}/"));
        let cookies = self.cookie_header_for("music.youtube.com").await;
        if !cookies.is_empty() {
            req = req.header(header::COOKIE, cookies);
        }
        if let Some(auth_hdr) = self.sapisidhash(YTM_ORIGIN).await {
            req = req
                .header(header::AUTHORIZATION, auth_hdr)
                .header("X-Goog-AuthUser", self.auth_user().await);
            if include_page_id && let Some(page_id) = self.page_id().await {
                req = req.header("X-Goog-PageId", page_id);
            }
        }
        req
    }

    /// Refresh Google's short-lived rotating auth cookies (`__Secure-1PSIDTS` / `3PSIDTS`)
    /// without running a browser.
    pub async fn rotate_cookies(&self, http: &reqwest::Client) -> Result<usize> {
        if !self.is_signed_in().await {
            return Ok(0);
        }
        let google_cookies = self.cookie_header_for("accounts.google.com").await;
        if google_cookies.is_empty() {
            return Ok(0);
        }

        let resp = http
            .post("https://accounts.google.com/RotateCookies")
            .header(header::USER_AGENT, CHROME_UA)
            .header(header::COOKIE, google_cookies)
            .header(header::CONTENT_TYPE, "application/json")
            .header(header::ORIGIN, "https://accounts.google.com")
            .header(header::REFERER, "https://accounts.google.com/")
            .body("[000,\"-0\"]")
            .send()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::Internal, format!("RotateCookies: {e}")))?;

        let status = resp.status();
        let updated = self.merge_set_cookies(".google.com", resp.headers()).await;
        debug!("RotateCookies -> HTTP {status}, updated {updated} cookies");
        Ok(updated)
    }
}

/// Launch a clean OAuth-like browser popup (`--app=https://music.youtube.com`, zero debugging flags),
/// watch its isolated SQLite Cookies file for `SAPISID` to auto-close the popup on completion,
/// then perform a 1-second headless cookie grab and delete the temp profile.
pub async fn run_oauth_like_login(
    browser_path: &Path,
    temp_profile_dir: &Path,
    mut cancel_rx: oneshot::Receiver<()>,
    max_wait: Duration,
) -> Result<SavedSession> {
    let _ = fs::remove_dir_all(temp_profile_dir);
    fs::create_dir_all(temp_profile_dir)?;
    fs::set_permissions(temp_profile_dir, fs::Permissions::from_mode(0o700))?;

    info!(
        "launching OAuth-like login popup via {} (profile={})",
        browser_path.display(),
        temp_profile_dir.display()
    );

    let mut child = Command::new(browser_path)
        .arg(format!("--user-data-dir={}", temp_profile_dir.display()))
        .arg(format!("--app={GOOGLE_SIGNIN_URL}"))
        .arg("--window-size=480,680")
        .arg("--no-first-run")
        .arg("--no-default-browser-check")
        .arg("--disable-sync")
        .arg("--disable-extensions")
        .spawn()
        .map_err(|e| SwampboxError::new(ErrorCode::Internal, format!("login popup: {e}")))?;

    let popup_pid = child.id().unwrap_or(0);
    let deadline = tokio::time::Instant::now() + max_wait;
    let mut auto_detected = false;
    let mut cancelled = false;

    loop {
        if child.try_wait()?.is_some() {
            debug!("login popup closed by user");
            break;
        }
        if tokio::time::Instant::now() >= deadline {
            warn!("login popup timed out after {}s", max_wait.as_secs());
            terminate_child(&mut child).await;
            let _ = fs::remove_dir_all(temp_profile_dir);
            return Err(SwampboxError::new(ErrorCode::Timeout, "sign-in timed out"));
        }

        let landed_on_ytm = popup_landed_on_ytm(popup_pid).await
            || has_youtube_sapisid_in_profile(temp_profile_dir);
        if landed_on_ytm {
            info!("detected Google sign-in completion — auto-closing login popup");
            auto_detected = true;
            // Give Chromium a brief moment to flush redirect & auth cookies to disk.
            tokio::time::sleep(Duration::from_millis(2200)).await;
            terminate_child(&mut child).await;
            break;
        }

        tokio::select! {
            _ = &mut cancel_rx => {
                info!("sign-in cancelled by user");
                cancelled = true;
                terminate_child(&mut child).await;
                break;
            }
            () = tokio::time::sleep(Duration::from_millis(400)) => {}
        }
    }

    if cancelled {
        let _ = fs::remove_dir_all(temp_profile_dir);
        return Err(SwampboxError::new(
            ErrorCode::NotSignedIn,
            "sign-in cancelled",
        ));
    }

    // Step 2: 1-second headless CDP grab to read decrypted cookies from the temp profile.
    let extract_res = extract_cookies_headless(browser_path, temp_profile_dir).await;
    let _ = fs::remove_dir_all(temp_profile_dir);

    let session = extract_res?;
    if find_sapisid(&session.cookies).is_none() {
        return Err(SwampboxError::new(
            ErrorCode::NotSignedIn,
            if auto_detected {
                "sign-in cookies were not persisted; please try again"
            } else {
                "sign-in window closed before signing in"
            },
        ));
    }
    Ok(session)
}

#[allow(unsafe_code)]
async fn terminate_child(child: &mut tokio::process::Child) {
    if let Some(pid) = child.id() {
        unsafe {
            libc::kill(pid as libc::pid_t, libc::SIGTERM);
        }
    }
    if tokio::time::timeout(Duration::from_secs(3), child.wait())
        .await
        .is_err()
    {
        let _ = child.kill().await;
        let _ = child.wait().await;
    }
}

#[allow(unsafe_code)]
fn make_pipe_pair() -> std::io::Result<(i32, i32)> {
    let mut fds = [0i32; 2];
    if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC) } != 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok((fds[0], fds[1]))
}

#[allow(unsafe_code)]
async fn extract_cookies_headless(browser_path: &Path, profile_dir: &Path) -> Result<SavedSession> {
    let (to_chrome_r, to_chrome_w) = make_pipe_pair()?;
    let (from_chrome_r, from_chrome_w) = make_pipe_pair()?;

    let mut cmd = Command::new(browser_path);
    cmd.arg("--headless=new")
        .arg(format!("--user-data-dir={}", profile_dir.display()))
        .arg("--remote-debugging-pipe")
        .arg("--no-first-run")
        .arg("--no-default-browser-check")
        .arg("about:blank");

    unsafe {
        cmd.pre_exec(move || {
            if libc::dup2(to_chrome_r, 3) < 0 {
                return Err(std::io::Error::last_os_error());
            }
            if libc::dup2(from_chrome_w, 4) < 0 {
                return Err(std::io::Error::last_os_error());
            }
            libc::fcntl(3, libc::F_SETFD, 0);
            libc::fcntl(4, libc::F_SETFD, 0);
            Ok(())
        });
    }

    let mut child = cmd.spawn().map_err(|e| {
        SwampboxError::new(ErrorCode::CdpError, format!("headless cookie grab: {e}"))
    })?;
    unsafe {
        libc::close(to_chrome_r);
        libc::close(from_chrome_w);
    }

    let std_reader = unsafe { fs::File::from_raw_fd(from_chrome_r) };
    let std_writer = unsafe { fs::File::from_raw_fd(to_chrome_w) };
    let res = cdp_send_one(
        tokio::fs::File::from_std(std_reader),
        tokio::fs::File::from_std(std_writer),
        "Storage.getCookies",
        Duration::from_secs(8),
    )
    .await;

    let _ = child.kill().await;
    let _ = child.wait().await;

    let val = res?;
    let mut cookies = Vec::new();
    if let Some(arr) = val.get("cookies").and_then(Value::as_array) {
        for c in arr {
            let domain = c.get("domain").and_then(Value::as_str).unwrap_or("");
            if !(domain.contains("youtube.com") || domain.contains("google.com")) {
                continue;
            }
            let name = c.get("name").and_then(Value::as_str).unwrap_or("");
            let value = c.get("value").and_then(Value::as_str).unwrap_or("");
            if name.is_empty() {
                continue;
            }
            cookies.push(SavedCookie {
                name: name.to_string(),
                value: value.to_string(),
                domain: domain.to_string(),
                path: c
                    .get("path")
                    .and_then(Value::as_str)
                    .unwrap_or("/")
                    .to_string(),
                secure: c.get("secure").and_then(Value::as_bool).unwrap_or(true),
            });
        }
    }

    Ok(SavedSession {
        cookies,
        page_id: None,
        auth_user: "0".to_string(),
        visitor_data: None,
    })
}

async fn cdp_send_one(
    reader: tokio::fs::File,
    mut writer: tokio::fs::File,
    method: &str,
    limit: Duration,
) -> Result<Value> {
    let mut frame = serde_json::to_vec(&json!({ "id": 1, "method": method, "params": {} }))?;
    frame.push(0);
    writer.write_all(&frame).await?;
    writer.flush().await?;

    let mut buf_reader = BufReader::new(reader);
    let mut buf = Vec::with_capacity(8192);
    tokio::time::timeout(limit, async {
        loop {
            buf.clear();
            if buf_reader.read_until(0, &mut buf).await? == 0 {
                return Err(SwampboxError::new(ErrorCode::CdpError, "CDP pipe closed"));
            }
            if buf.last() == Some(&0) {
                buf.pop();
            }
            let Ok(msg) = serde_json::from_slice::<Value>(&buf) else {
                continue;
            };
            if msg.get("id").and_then(Value::as_u64) != Some(1) {
                continue;
            }
            if let Some(err) = msg.get("error") {
                let message = err
                    .get("message")
                    .and_then(Value::as_str)
                    .unwrap_or("cdp error");
                return Err(SwampboxError::new(ErrorCode::CdpError, message));
            }
            return Ok(msg.get("result").cloned().unwrap_or(Value::Null));
        }
    })
    .await
    .map_err(|_| SwampboxError::new(ErrorCode::Timeout, format!("CDP timeout on {method}")))?
}

/// Detect when the `--app=ServiceLogin` popup has redirected onto `music.youtube.com`
/// by inspecting the Hyprland window title for the popup's PID.
async fn popup_landed_on_ytm(popup_pid: u32) -> bool {
    if popup_pid == 0 {
        return false;
    }
    let Ok(out) = Command::new("hyprctl")
        .args(["clients", "-j"])
        .output()
        .await
    else {
        return false;
    };
    if !out.status.success() {
        return false;
    }
    let Ok(Value::Array(clients)) = serde_json::from_slice::<Value>(&out.stdout) else {
        return false;
    };
    for c in clients {
        let pid = c.get("pid").and_then(Value::as_u64).unwrap_or(0) as u32;
        if pid != popup_pid {
            continue;
        }
        let title = c.get("title").and_then(Value::as_str).unwrap_or("");
        if title.contains("YouTube Music") {
            return true;
        }
    }
    false
}

/// Non-locking heuristic check: Chromium stores cookie `name` and `host_key` in plaintext
/// inside `Default/Cookies` (and its `-wal` file), even though values are encrypted.
fn has_youtube_sapisid_in_profile(profile_dir: &Path) -> bool {
    let candidates = [
        profile_dir.join("Default/Cookies"),
        profile_dir.join("Default/Cookies-wal"),
        profile_dir.join("Default/Network/Cookies"),
        profile_dir.join("Default/Network/Cookies-wal"),
    ];
    let mut saw_youtube = false;
    let mut saw_sapisid = false;
    for path in candidates {
        if let Ok(bytes) = fs::read(&path) {
            if bytes_contains(&bytes, b".youtube.com") {
                saw_youtube = true;
            }
            if bytes_contains(&bytes, b"SAPISID") || bytes_contains(&bytes, b"__Secure-3PAPISID") {
                saw_sapisid = true;
            }
            if saw_youtube && saw_sapisid {
                return true;
            }
        }
    }
    false
}

fn bytes_contains(haystack: &[u8], needle: &[u8]) -> bool {
    !needle.is_empty() && haystack.windows(needle.len()).any(|w| w == needle)
}

fn find_sapisid(cookies: &[SavedCookie]) -> Option<&str> {
    cookies
        .iter()
        .find(|c| {
            c.domain.contains("youtube.com")
                && (c.name == "SAPISID" || c.name == "__Secure-3PAPISID")
                && !c.value.is_empty()
        })
        .map(|c| c.value.as_str())
}

pub fn build_cookie_header(cookies: &[SavedCookie], host: &str) -> String {
    let mut map = BTreeMap::new();
    for c in cookies {
        let d = c.domain.trim_start_matches('.');
        if d == host || host.ends_with(&format!(".{d}")) {
            map.insert(c.name.as_str(), c.value.as_str());
        }
    }
    map.into_iter()
        .map(|(k, v)| format!("{k}={v}"))
        .collect::<Vec<_>>()
        .join("; ")
}

pub fn compute_sapisidhash(sapisid: &str, origin: &str, ts_secs: u64) -> String {
    let digest = swampbox_core::sha1_hex(format!("{ts_secs} {sapisid} {origin}").as_bytes());
    format!("SAPISIDHASH {ts_secs}_{digest}")
}

fn unix_now_secs() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_secs())
}

fn domains_equivalent(a: &str, b: &str) -> bool {
    a.trim_start_matches('.')
        .eq_ignore_ascii_case(b.trim_start_matches('.'))
}

fn parse_set_cookie(raw: &str, default_domain: &str) -> Option<SavedCookie> {
    let mut parts = raw.split(';');
    let pair = parts.next()?.trim();
    let (name, value) = pair.split_once('=')?;
    let name = name.trim();
    let value = value.trim();
    if name.is_empty() {
        return None;
    }
    let mut domain = default_domain.to_string();
    let mut path = "/".to_string();
    let mut secure = false;
    for attr in parts {
        let attr = attr.trim();
        if attr.eq_ignore_ascii_case("secure") {
            secure = true;
        } else if let Some((k, v)) = attr.split_once('=') {
            if k.trim().eq_ignore_ascii_case("domain") {
                let d = v.trim();
                if !d.is_empty() {
                    domain = d.to_string();
                }
            } else if k.trim().eq_ignore_ascii_case("path") {
                path = v.trim().to_string();
            }
        }
    }
    Some(SavedCookie {
        name: name.to_string(),
        value: value.to_string(),
        domain,
        path,
        secure,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn computes_standard_sapisidhash() {
        let h = compute_sapisidhash("test_sapisid", "https://music.youtube.com", 1_700_000_000);
        assert!(h.starts_with("SAPISIDHASH 1700000000_"));
        assert_eq!(h.len(), "SAPISIDHASH 1700000000_".len() + 40);
    }

    #[test]
    fn filters_cookies_by_domain_suffix() {
        let cookies = vec![
            SavedCookie {
                name: "SAPISID".into(),
                value: "abc".into(),
                domain: ".youtube.com".into(),
                path: "/".into(),
                secure: true,
            },
            SavedCookie {
                name: "SID".into(),
                value: "xyz".into(),
                domain: ".google.com".into(),
                path: "/".into(),
                secure: true,
            },
        ];
        assert_eq!(
            build_cookie_header(&cookies, "music.youtube.com"),
            "SAPISID=abc"
        );
        assert_eq!(
            build_cookie_header(&cookies, "accounts.google.com"),
            "SID=xyz"
        );
    }

    #[test]
    fn parses_set_cookie_attributes() {
        let parsed = parse_set_cookie(
            "__Secure-1PSIDTS=fresh_val; Domain=.google.com; Path=/; Secure; HttpOnly",
            ".youtube.com",
        )
        .unwrap();
        assert_eq!(parsed.name, "__Secure-1PSIDTS");
        assert_eq!(parsed.value, "fresh_val");
        assert_eq!(parsed.domain, ".google.com");
        assert!(parsed.secure);
    }

    #[test]
    fn detects_sapisid_bytes_in_sqlite_blob() {
        assert!(bytes_contains(
            b"\x00.youtube.com\x00SAPISID\x00",
            b".youtube.com"
        ));
        assert!(bytes_contains(
            b"\x00.youtube.com\x00SAPISID\x00",
            b"SAPISID"
        ));
        assert!(!bytes_contains(b"\x00.youtube.com\x00PREF\x00", b"SAPISID"));
    }
}
