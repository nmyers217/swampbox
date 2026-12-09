use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::{Duration, SystemTime};

use percent_encoding::{NON_ALPHANUMERIC, percent_decode_str, utf8_percent_encode};
use serde_json::Value;
use sha2::{Digest, Sha256};
use swampbox_core::ART_ALLOWED_HOSTS;
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{Mutex, Notify, Semaphore};
use tracing::{debug, warn};
use url::Url;

const MAX_ART_BYTES: usize = 8 * 1024 * 1024;
const FETCH_TIMEOUT: Duration = Duration::from_secs(12);

/// Bounded, concurrency-limited, singleflight disk cache + loopback HTTP/1.1 proxy
/// for YouTube Music artwork. Ensures QML never hits Google/YouTube CDNs directly
/// and prevents HTTP/2 GOAWAY throttling.
#[derive(Debug, Clone)]
pub struct ArtCache {
    inner: Arc<ArtCacheInner>,
}

#[derive(Debug)]
struct ArtCacheInner {
    dir: PathBuf,
    max_bytes: u64,
    client: reqwest::Client,
    semaphore: Arc<Semaphore>,
    in_flight: Mutex<HashMap<String, Arc<Notify>>>,
    base_url: String,
}

impl ArtCache {
    /// Start the artwork cache and bind its loopback HTTP/1.1 server on `127.0.0.1:0`.
    pub async fn start(
        dir: PathBuf,
        max_bytes: u64,
        max_concurrency: usize,
        client: reqwest::Client,
    ) -> Result<(Self, tokio::task::JoinHandle<()>)> {
        tokio::fs::create_dir_all(&dir).await?;

        let listener = TcpListener::bind("127.0.0.1:0").await?;
        let addr = listener.local_addr()?;
        let base_url = format!("http://{addr}");

        let cache = Self {
            inner: Arc::new(ArtCacheInner {
                dir,
                max_bytes,
                client,
                semaphore: Arc::new(Semaphore::new(max_concurrency.max(1))),
                in_flight: Mutex::new(HashMap::new()),
                base_url,
            }),
        };

        let server_cache = cache.clone();
        let handle = tokio::spawn(async move {
            loop {
                match listener.accept().await {
                    Ok((stream, _)) => {
                        let c = server_cache.clone();
                        tokio::spawn(async move {
                            if let Err(e) = handle_http_connection(stream, c).await {
                                debug!("art loopback connection ended: {e}");
                            }
                        });
                    }
                    Err(e) => {
                        warn!("art loopback accept error: {e}");
                        tokio::time::sleep(Duration::from_millis(100)).await;
                    }
                }
            }
        });

        Ok((cache, handle))
    }

    pub fn base_url(&self) -> &str {
        &self.inner.base_url
    }

    fn unwrap_proxy_url(input: &str) -> String {
        if let Some(rest) = input.strip_prefix("http://127.0.0.1:")
            && let Some((_, encoded)) = rest.split_once("/art?u=")
            && let Ok(decoded) = percent_decode_str(encoded).decode_utf8()
        {
            return decoded.into_owned();
        }
        input.to_string()
    }

    /// Build a loopback proxy URL for an allowlisted remote HTTPS artwork URL.
    /// Also re-proxies loopback `/art?u=` URLs from previous daemon runs (different ephemeral port).
    pub fn proxy_url(&self, remote: &str) -> Option<String> {
        let unwrapped = Self::unwrap_proxy_url(remote);
        validate_art_url(&unwrapped).ok()?;
        let encoded = utf8_percent_encode(&unwrapped, NON_ALPHANUMERIC).to_string();
        Some(format!("{}/art?u={encoded}", self.inner.base_url))
    }

    /// Recursively rewrite allowlisted remote image URLs in JSON payloads (`thumb`, `avatar`, etc.)
    /// so QML `Image` loads exclusively from our loopback cache.
    pub fn rewrite_json(&self, value: &mut Value) {
        match value {
            Value::Object(map) => {
                for (k, v) in map.iter_mut() {
                    if matches!(k.as_str(), "thumb" | "avatar" | "art" | "image")
                        && let Some(raw) = v.as_str()
                        && let Some(proxied) = self.proxy_url(raw)
                    {
                        *v = Value::String(proxied);
                        continue;
                    }
                    self.rewrite_json(v);
                }
            }
            Value::Array(items) => {
                for item in items {
                    self.rewrite_json(item);
                }
            }
            _ => {}
        }
    }

    /// Ensure an allowlisted artwork URL (or our own loopback proxy URL) is downloaded and cached
    /// on disk, returning its local file path.
    pub async fn fetch_to_disk(&self, raw_url: &str) -> Result<PathBuf> {
        let candidate = Self::unwrap_proxy_url(raw_url);
        let parsed = validate_art_url(&candidate)?;
        let normalized = parsed.as_str();
        let key = cache_key(normalized);
        let path = self.inner.dir.join(&key);

        if tokio::fs::try_exists(&path).await.unwrap_or(false) {
            return Ok(path);
        }

        // Singleflight: if another task is already fetching this exact key, wait for it.
        loop {
            let existing = {
                let mut map = self.inner.in_flight.lock().await;
                if let Some(notify) = map.get(&key) {
                    Some(Arc::clone(notify))
                } else {
                    map.insert(key.clone(), Arc::new(Notify::new()));
                    None
                }
            };

            if let Some(notify) = existing {
                notify.notified().await;
                if tokio::fs::try_exists(&path).await.unwrap_or(false) {
                    return Ok(path);
                }
                // Previous attempt failed; retry once as leader.
                continue;
            }
            break;
        }

        let fetch_result = self.download_and_store(normalized, &path).await;

        // Wake any waiters regardless of success/failure.
        if let Some(notify) = self.inner.in_flight.lock().await.remove(&key) {
            notify.notify_waiters();
        }

        fetch_result?;
        let cache_clone = self.clone();
        tokio::spawn(async move {
            let _ = cache_clone.enforce_lru_budget().await;
        });
        Ok(path)
    }

    /// Clear all cached artwork files.
    pub async fn clear(&self) -> Result<u64> {
        let mut removed = 0_u64;
        let mut entries = tokio::fs::read_dir(&self.inner.dir).await?;
        while let Some(entry) = entries.next_entry().await? {
            if entry.file_type().await.is_ok_and(|t| t.is_file())
                && tokio::fs::remove_file(entry.path()).await.is_ok()
            {
                removed += 1;
            }
        }
        Ok(removed)
    }

    async fn download_and_store(&self, url: &str, path: &Path) -> Result<()> {
        let _permit = self
            .inner
            .semaphore
            .acquire()
            .await
            .map_err(|_| SwampboxError::new(ErrorCode::ArtFailed, "semaphore closed"))?;

        if tokio::fs::try_exists(path).await.unwrap_or(false) {
            return Ok(());
        }

        let resp = self
            .inner
            .client
            .get(url)
            .timeout(FETCH_TIMEOUT)
            .header(
                reqwest::header::USER_AGENT,
                format!("Swampbox/{}", swampbox_core::VERSION),
            )
            .send()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::ArtFailed, format!("fetch failed: {e}")))?;

        if !resp.status().is_success() {
            return Err(SwampboxError::new(
                ErrorCode::ArtFailed,
                format!("upstream HTTP {}", resp.status()),
            ));
        }

        if let Some(len) = resp.content_length()
            && len as usize > MAX_ART_BYTES
        {
            return Err(SwampboxError::new(
                ErrorCode::ArtFailed,
                "artwork exceeds size limit",
            ));
        }

        let bytes = resp
            .bytes()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::ArtFailed, format!("read body: {e}")))?;

        if bytes.is_empty() || bytes.len() > MAX_ART_BYTES {
            return Err(SwampboxError::new(
                ErrorCode::ArtFailed,
                "artwork body invalid size",
            ));
        }

        let tmp = path.with_extension("tmp");
        tokio::fs::write(&tmp, &bytes).await?;
        tokio::fs::rename(&tmp, path).await?;
        Ok(())
    }

    async fn enforce_lru_budget(&self) -> std::io::Result<()> {
        let mut files: Vec<(PathBuf, u64, SystemTime)> = Vec::new();
        let mut total = 0_u64;

        let mut entries = tokio::fs::read_dir(&self.inner.dir).await?;
        while let Some(entry) = entries.next_entry().await? {
            let meta = match entry.metadata().await {
                Ok(m) if m.is_file() => m,
                _ => continue,
            };
            let len = meta.len();
            let modified = meta.modified().unwrap_or(SystemTime::UNIX_EPOCH);
            total = total.saturating_add(len);
            files.push((entry.path(), len, modified));
        }

        if total <= self.inner.max_bytes {
            return Ok(());
        }

        files.sort_by_key(|(_, _, mtime)| *mtime);
        let target = (self.inner.max_bytes * 8) / 10;
        for (path, len, _) in files {
            if total <= target {
                break;
            }
            if tokio::fs::remove_file(&path).await.is_ok() {
                total = total.saturating_sub(len);
            }
        }
        Ok(())
    }
}

pub fn validate_art_url(raw: &str) -> Result<Url> {
    let parsed =
        Url::parse(raw).map_err(|_| SwampboxError::new(ErrorCode::ArtForbidden, "invalid url"))?;
    if parsed.scheme() != "https" {
        return Err(SwampboxError::new(
            ErrorCode::ArtForbidden,
            "artwork must use https",
        ));
    }
    let host = parsed
        .host_str()
        .ok_or_else(|| SwampboxError::new(ErrorCode::ArtForbidden, "missing host"))?;
    if !ART_ALLOWED_HOSTS.contains(&host) {
        return Err(SwampboxError::new(
            ErrorCode::ArtForbidden,
            format!("host not allowed: {host}"),
        ));
    }
    Ok(parsed)
}

fn cache_key(url: &str) -> String {
    let mut hasher = Sha256::new();
    hasher.update(url.as_bytes());
    swampbox_core::hex_encode(&hasher.finalize())
}

fn sniff_content_type(bytes: &[u8]) -> &'static str {
    if bytes.starts_with(&[0x89, b'P', b'N', b'G']) {
        "image/png"
    } else if bytes.starts_with(&[0xFF, 0xD8, 0xFF]) {
        "image/jpeg"
    } else if bytes.len() >= 12 && &bytes[0..4] == b"RIFF" && &bytes[8..12] == b"WEBP" {
        "image/webp"
    } else {
        "application/octet-stream"
    }
}

async fn handle_http_connection(mut stream: TcpStream, cache: ArtCache) -> std::io::Result<()> {
    let mut reader = BufReader::new(&mut stream);
    let mut req_line = String::new();
    if reader.read_line(&mut req_line).await? == 0 {
        return Ok(());
    }

    // Drain remaining request headers (capped to avoid abuse).
    let mut header_line = String::new();
    for _ in 0..64 {
        header_line.clear();
        let n = reader.read_line(&mut header_line).await?;
        if n == 0 || header_line == "\r\n" || header_line == "\n" {
            break;
        }
    }

    let mut parts = req_line.split_whitespace();
    let method = parts.next().unwrap_or("");
    let target = parts.next().unwrap_or("");

    if method != "GET" && method != "HEAD" {
        return write_http_error(reader.into_inner(), 405, "Method Not Allowed").await;
    }

    let Some(raw_query) = target.strip_prefix("/art?u=") else {
        return write_http_error(reader.into_inner(), 404, "Not Found").await;
    };

    let Ok(decoded_url) = percent_decode_str(raw_query).decode_utf8() else {
        return write_http_error(reader.into_inner(), 400, "Bad Request").await;
    };

    let socket = reader.into_inner();
    match cache.fetch_to_disk(&decoded_url).await {
        Ok(path) => match tokio::fs::read(&path).await {
            Ok(bytes) => {
                let ctype = sniff_content_type(&bytes);
                let header = format!(
                    "HTTP/1.1 200 OK\r\nContent-Type: {ctype}\r\nContent-Length: {}\r\nCache-Control: public, max-age=86400\r\nConnection: close\r\n\r\n",
                    bytes.len()
                );
                socket.write_all(header.as_bytes()).await?;
                if method == "GET" {
                    socket.write_all(&bytes).await?;
                }
                socket.flush().await
            }
            Err(_) => write_http_error(socket, 500, "Read Error").await,
        },
        Err(e) if e.code() == ErrorCode::ArtForbidden => {
            write_http_error(socket, 403, "Forbidden").await
        }
        Err(_) => write_http_error(socket, 502, "Bad Gateway").await,
    }
}

async fn write_http_error(
    socket: &mut TcpStream,
    status: u16,
    reason: &str,
) -> std::io::Result<()> {
    let resp =
        format!("HTTP/1.1 {status} {reason}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    socket.write_all(resp.as_bytes()).await?;
    socket.flush().await
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    use tempfile::tempdir;

    #[test]
    fn rejects_non_https_and_untrusted_hosts() {
        assert!(validate_art_url("https://lh3.googleusercontent.com/abc=w544-h544").is_ok());
        assert!(validate_art_url("http://lh3.googleusercontent.com/abc").is_err());
        assert!(validate_art_url("https://evil.example.com/tracker.png").is_err());
        assert!(validate_art_url("file:///etc/passwd").is_err());
    }

    #[tokio::test]
    async fn rewrites_allowed_thumbs_and_serves_cached_art() {
        let tmp = tempdir().unwrap();
        let (cache, handle) = ArtCache::start(
            tmp.path().to_path_buf(),
            1024 * 1024,
            2,
            reqwest::Client::new(),
        )
        .await
        .unwrap();

        let remote = "https://lh3.googleusercontent.com/test-cover=w240-h240";
        let key = cache_key(remote);
        let fake_png = [0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A];
        tokio::fs::write(tmp.path().join(&key), fake_png)
            .await
            .unwrap();

        let mut payload = json!({
            "title": "Demo",
            "thumb": remote,
            "nested": [{ "avatar": remote, "other": "https://evil.example.com/x.png" }]
        });
        cache.rewrite_json(&mut payload);

        let proxied = payload["thumb"].as_str().unwrap();
        assert!(proxied.starts_with(cache.base_url()));
        assert_eq!(
            payload["nested"][0]["other"],
            "https://evil.example.com/x.png"
        );

        let resp = reqwest::get(proxied).await.unwrap();
        assert_eq!(resp.status(), 200);
        assert_eq!(resp.headers()["content-type"], "image/png");
        assert_eq!(resp.bytes().await.unwrap().as_ref(), &fake_png);

        // Unwrapping our own loopback proxy URL resolves directly to the local disk file.
        let disk_path = cache.fetch_to_disk(proxied).await.unwrap();
        assert_eq!(disk_path, tmp.path().join(&key));

        handle.abort();
    }
}
