use std::collections::BTreeMap;
use std::fs;
use std::io::{BufRead, BufReader, Write};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::fs::PermissionsExt;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command};
use std::sync::Arc;
use std::time::{Duration, Instant};

use crate::http::{HttpClient, HttpRequest, HttpResponse};
use log::{debug, info, warn};
use serde::{Deserialize, Deserializer, Serialize, Serializer};
use serde_json::{Map, Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::{now_ms, sha1_hex, write_json_0600};
use tokio::sync::{RwLock, oneshot};

pub const YTM_ORIGIN: &str = "https://music.youtube.com";
const GOOGLE_SIGNIN_URL: &str = "https://accounts.google.com/ServiceLogin?service=youtube&uilel=3&passive=true&continue=https%3A%2F%2Fmusic.youtube.com%2F";
pub const CHROME_UA: &str = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36";

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SavedCookie {
    pub name: String,
    pub value: String,
    pub domain: String,
}

impl Serialize for SavedCookie {
    fn serialize<S: Serializer>(&self, serializer: S) -> std::result::Result<S::Ok, S::Error> {
        json!({
            "name": self.name,
            "value": self.value,
            "domain": self.domain,
        })
        .serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for SavedCookie {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> std::result::Result<Self, D::Error> {
        let obj = Map::<String, Value>::deserialize(deserializer)?;
        Ok(Self {
            name: obj
                .get("name")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string(),
            value: obj
                .get("value")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string(),
            domain: obj
                .get("domain")
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string(),
        })
    }
}

#[derive(Debug, Clone, Default)]
pub struct SavedSession {
    pub cookies: Vec<SavedCookie>,
    pub page_id: Option<String>,
    pub auth_user: String,
    pub visitor_data: Option<String>,
}

impl Serialize for SavedSession {
    fn serialize<S: Serializer>(&self, serializer: S) -> std::result::Result<S::Ok, S::Error> {
        json!({
            "cookies": self.cookies,
            "page_id": self.page_id,
            "auth_user": self.auth_user,
            "visitor_data": self.visitor_data,
        })
        .serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for SavedSession {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> std::result::Result<Self, D::Error> {
        let mut obj = Map::<String, Value>::deserialize(deserializer)?;
        let cookies = obj
            .remove("cookies")
            .and_then(|v| serde_json::from_value(v).ok())
            .unwrap_or_default();
        let page_id = obj
            .remove("page_id")
            .and_then(|v| v.as_str().map(str::to_string));
        let auth_user = obj
            .remove("auth_user")
            .and_then(|v| v.as_str().map(str::to_string))
            .unwrap_or_else(default_auth_user);
        let visitor_data = obj
            .remove("visitor_data")
            .and_then(|v| v.as_str().map(str::to_string));
        Ok(Self {
            cookies,
            page_id,
            auth_user,
            visitor_data,
        })
    }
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
        find_sapisid(&self.inner.read().await.cookies).is_some()
    }

    pub async fn page_id(&self) -> Option<String> {
        self.inner.read().await.page_id.clone()
    }

    pub async fn visitor_data(&self) -> Option<String> {
        self.inner.read().await.visitor_data.clone()
    }

    async fn persist_update(&self, mutate: impl FnOnce(&mut SavedSession) -> bool) -> Result<()> {
        let snapshot = {
            let mut guard = self.inner.write().await;
            if !mutate(&mut guard) {
                return Ok(());
            }
            guard.clone()
        };
        write_json_0600(&self.path, &snapshot, true)?;
        Ok(())
    }

    pub async fn set_visitor_data(&self, visitor: String) {
        if visitor.is_empty() {
            return;
        }
        let _ = self
            .persist_update(|s| {
                if s.visitor_data.as_deref() == Some(visitor.as_str()) {
                    false
                } else {
                    s.visitor_data = Some(visitor);
                    true
                }
            })
            .await;
    }

    pub async fn set_page_id(&self, page_id: Option<String>) -> Result<()> {
        let cleaned = page_id
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty());
        self.persist_update(|s| {
            s.page_id = cleaned;
            true
        })
        .await
    }

    pub async fn replace_session(&self, session: SavedSession) -> Result<()> {
        self.persist_update(|s| {
            *s = session;
            true
        })
        .await
    }

    pub async fn clear(&self) -> Result<()> {
        *self.inner.write().await = SavedSession::default();
        if self.path.exists() {
            fs::remove_file(&self.path)?;
        }
        Ok(())
    }

    pub async fn cookie_header_for(&self, host: &str) -> String {
        build_cookie_header(&self.inner.read().await.cookies, host)
    }

    /// Merge `Set-Cookie` headers from a response into the jar and persist if changed.
    pub async fn merge_set_cookies(&self, default_domain: &str, resp: &HttpResponse) -> usize {
        let updates: Vec<SavedCookie> = resp
            .headers_all("set-cookie")
            .filter_map(|v| parse_set_cookie(v, default_domain))
            .collect();
        let count = updates.len();
        if count == 0 {
            return 0;
        }
        if let Err(e) = self
            .persist_update(|s| {
                for upd in updates {
                    if let Some(existing) = s
                        .cookies
                        .iter_mut()
                        .find(|c| c.name == upd.name && domains_equivalent(&c.domain, &upd.domain))
                    {
                        existing.value = upd.value;
                    } else {
                        s.cookies.push(upd);
                    }
                }
                true
            })
            .await
        {
            warn!("failed to persist updated session cookies: {e}");
        }
        count
    }

    /// Attach standard YouTube Music browser headers, cookies, SAPISIDHASH, AuthUser, and optional PageId.
    pub async fn apply_ytm_headers(
        &self,
        mut req: HttpRequest,
        include_page_id: bool,
    ) -> HttpRequest {
        req = req
            .header("User-Agent", CHROME_UA)
            .header("Origin", YTM_ORIGIN)
            .header("Referer", format!("{YTM_ORIGIN}/"));

        let guard = self.inner.read().await;
        let cookies = build_cookie_header(&guard.cookies, "music.youtube.com");
        if !cookies.is_empty() {
            req = req.header("Cookie", cookies);
        }
        if let Some(sapisid) = find_sapisid(&guard.cookies) {
            let auth_user = if guard.auth_user.is_empty() {
                "0"
            } else {
                &guard.auth_user
            };
            req = req
                .header(
                    "Authorization",
                    compute_sapisidhash(sapisid, YTM_ORIGIN, now_ms() / 1000),
                )
                .header("X-Goog-AuthUser", auth_user);
            if include_page_id && let Some(page_id) = &guard.page_id {
                req = req.header("X-Goog-PageId", page_id);
            }
        }
        req
    }

    /// Refresh Google's short-lived rotating auth cookies (`__Secure-1PSIDTS` / `3PSIDTS`)
    /// without running a browser.
    pub async fn rotate_cookies(&self, http: &HttpClient) -> Result<usize> {
        if !self.is_signed_in().await {
            return Ok(0);
        }
        let google_cookies = self.cookie_header_for("accounts.google.com").await;
        if google_cookies.is_empty() {
            return Ok(0);
        }

        let resp = http
            .post("https://accounts.google.com/RotateCookies")
            .header("User-Agent", CHROME_UA)
            .header("Cookie", google_cookies)
            .header("Content-Type", "application/json")
            .header("Origin", "https://accounts.google.com")
            .header("Referer", "https://accounts.google.com/")
            .body("[000,\"-0\"]")
            .send()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::Internal, format!("RotateCookies: {e}")))?;

        let status = resp.status;
        let updated = self.merge_set_cookies(".google.com", &resp).await;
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

    let popup_pid = child.id();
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

        if popup_landed_on_ytm(popup_pid).await || has_youtube_sapisid_in_profile(temp_profile_dir)
        {
            info!("detected Google sign-in completion — auto-closing login popup");
            auto_detected = true;
            tokio::time::sleep(Duration::from_millis(2200)).await;
            terminate_child(&mut child).await;
            break;
        }

        if matches!(
            crate::select2(
                &mut cancel_rx,
                tokio::time::sleep(Duration::from_millis(400))
            )
            .await,
            crate::Either::Left(_)
        ) {
            info!("sign-in cancelled by user");
            cancelled = true;
            terminate_child(&mut child).await;
            break;
        }
    }

    if cancelled {
        let _ = fs::remove_dir_all(temp_profile_dir);
        return Err(SwampboxError::new(
            ErrorCode::NotSignedIn,
            "sign-in cancelled",
        ));
    }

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
async fn terminate_child(child: &mut Child) {
    let pid = child.id();
    unsafe { libc::kill(pid.cast_signed(), libc::SIGTERM) };
    let deadline = Instant::now() + Duration::from_secs(3);
    while Instant::now() < deadline {
        if child.try_wait().ok().flatten().is_some() {
            return;
        }
        tokio::time::sleep(Duration::from_millis(50)).await;
    }
    let _ = child.kill();
    let _ = child.wait();
}

#[allow(unsafe_code)]
fn make_pipe_pair() -> std::io::Result<(OwnedFd, OwnedFd)> {
    let mut fds = [0i32; 2];
    if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC) } != 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok(unsafe { (OwnedFd::from_raw_fd(fds[0]), OwnedFd::from_raw_fd(fds[1])) })
}

#[allow(unsafe_code)]
async fn extract_cookies_headless(browser_path: &Path, profile_dir: &Path) -> Result<SavedSession> {
    let (to_chrome_r, to_chrome_w) = make_pipe_pair()?;
    let (from_chrome_r, from_chrome_w) = make_pipe_pair()?;
    let (in_raw, out_raw) = (to_chrome_r.as_raw_fd(), from_chrome_w.as_raw_fd());

    let mut cmd = Command::new(browser_path);
    cmd.arg("--headless=new")
        .arg(format!("--user-data-dir={}", profile_dir.display()))
        .arg("--remote-debugging-pipe")
        .arg("--no-first-run")
        .arg("--no-default-browser-check")
        .arg("about:blank");

    unsafe {
        cmd.pre_exec(move || {
            if libc::dup2(in_raw, 3) < 0 || libc::dup2(out_raw, 4) < 0 {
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
    drop((to_chrome_r, from_chrome_w));

    let res = tokio::task::spawn_blocking(move || {
        cdp_send_one_sync(
            fs::File::from(from_chrome_r),
            fs::File::from(to_chrome_w),
            "Storage.getCookies",
            Duration::from_secs(8),
        )
    })
    .await
    .map_err(|e| SwampboxError::new(ErrorCode::CdpError, format!("cdp join: {e}")))?;

    let _ = child.kill();
    let _ = child.wait();

    let val = res?;
    let mut cookies = Vec::new();
    if let Some(arr) = val.get("cookies").and_then(Value::as_array) {
        for c in arr {
            let domain = c["domain"].as_str().unwrap_or("");
            let name = c["name"].as_str().unwrap_or("");
            if name.is_empty() || !(domain.contains("youtube.com") || domain.contains("google.com"))
            {
                continue;
            }
            cookies.push(SavedCookie {
                name: name.to_string(),
                value: c["value"].as_str().unwrap_or("").to_string(),
                domain: domain.to_string(),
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

#[allow(unsafe_code)]
fn cdp_send_one_sync(
    reader: fs::File,
    mut writer: fs::File,
    method: &str,
    limit: Duration,
) -> Result<Value> {
    let mut frame = serde_json::to_vec(&json!({ "id": 1, "method": method, "params": {} }))?;
    frame.push(0);
    writer.write_all(&frame)?;
    writer.flush()?;

    let raw_fd = reader.as_raw_fd();
    let mut buf_reader = BufReader::new(reader);
    let mut buf = Vec::with_capacity(8192);
    let deadline = Instant::now() + limit;
    loop {
        let Some(rem) = deadline.checked_duration_since(Instant::now()) else {
            return Err(SwampboxError::new(
                ErrorCode::Timeout,
                format!("CDP timeout on {method}"),
            ));
        };
        if buf_reader.buffer().is_empty() {
            let mut pfd = libc::pollfd {
                fd: raw_fd,
                events: libc::POLLIN,
                revents: 0,
            };
            let ms = i32::try_from(rem.as_millis()).unwrap_or(i32::MAX);
            let rc = unsafe { libc::poll(&raw mut pfd, 1, ms) };
            if rc == 0 {
                return Err(SwampboxError::new(
                    ErrorCode::Timeout,
                    format!("CDP timeout on {method}"),
                ));
            }
            if rc < 0 {
                let err = std::io::Error::last_os_error();
                if err.kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(err.into());
            }
        }

        buf.clear();
        if buf_reader.read_until(0, &mut buf)? == 0 {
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
            let message = err["message"].as_str().unwrap_or("cdp error");
            return Err(SwampboxError::new(ErrorCode::CdpError, message));
        }
        return Ok(msg.get("result").cloned().unwrap_or(Value::Null));
    }
}

async fn popup_landed_on_ytm(popup_pid: u32) -> bool {
    if popup_pid == 0 {
        return false;
    }
    let Ok(Ok(out)) =
        tokio::task::spawn_blocking(|| Command::new("hyprctl").args(["clients", "-j"]).output())
            .await
    else {
        return false;
    };
    let Ok(Value::Array(clients)) = serde_json::from_slice::<Value>(&out.stdout) else {
        return false;
    };
    out.status.success()
        && clients.iter().any(|c| {
            c["pid"].as_u64() == Some(u64::from(popup_pid))
                && c["title"]
                    .as_str()
                    .is_some_and(|t| t.contains("YouTube Music"))
        })
}

fn has_youtube_sapisid_in_profile(profile_dir: &Path) -> bool {
    let mut saw_youtube = false;
    let mut saw_sapisid = false;
    for rel in [
        "Default/Cookies",
        "Default/Cookies-wal",
        "Default/Network/Cookies",
        "Default/Network/Cookies-wal",
    ] {
        if let Ok(bytes) = fs::read(profile_dir.join(rel)) {
            saw_youtube |= bytes_contains(&bytes, b".youtube.com");
            saw_sapisid |=
                bytes_contains(&bytes, b"SAPISID") || bytes_contains(&bytes, b"__Secure-3PAPISID");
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

fn build_cookie_header(cookies: &[SavedCookie], host: &str) -> String {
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

fn compute_sapisidhash(sapisid: &str, origin: &str, ts_secs: u64) -> String {
    let digest = sha1_hex(format!("{ts_secs} {sapisid} {origin}").as_bytes());
    format!("SAPISIDHASH {ts_secs}_{digest}")
}

fn domains_equivalent(a: &str, b: &str) -> bool {
    a.trim_start_matches('.')
        .eq_ignore_ascii_case(b.trim_start_matches('.'))
}

fn parse_set_cookie(raw: &str, default_domain: &str) -> Option<SavedCookie> {
    let mut parts = raw.split(';');
    let (name, value) = parts.next()?.trim().split_once('=')?;
    let (name, value) = (name.trim(), value.trim());
    if name.is_empty() {
        return None;
    }
    let domain = parts
        .find_map(|attr| {
            let (k, v) = attr.split_once('=')?;
            (k.trim().eq_ignore_ascii_case("domain") && !v.trim().is_empty())
                .then(|| v.trim().to_string())
        })
        .unwrap_or_else(|| default_domain.to_string());
    Some(SavedCookie {
        name: name.to_string(),
        value: value.to_string(),
        domain,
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
            },
            SavedCookie {
                name: "SID".into(),
                value: "xyz".into(),
                domain: ".google.com".into(),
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
