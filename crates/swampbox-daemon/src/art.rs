use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant, SystemTime};

use log::{debug, warn};
use serde_json::Value;
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::{ART_ALLOWED_HOSTS, sha1_hex};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{Mutex, Semaphore, watch};

use crate::http::{HttpClient, extract_https_host, percent_decode_utf8, percent_encode_unreserved};

const MAX_ART_BYTES: usize = 8 * 1024 * 1024;
const FETCH_TIMEOUT: Duration = Duration::from_secs(12);
const LRU_SWEEP_INTERVAL: Duration = Duration::from_secs(30);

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
    client: HttpClient,
    semaphore: Semaphore,
    in_flight: Mutex<HashMap<String, watch::Receiver<bool>>>,
    lru_running: AtomicBool,
    last_lru_sweep: std::sync::Mutex<Option<Instant>>,
    base_url: String,
}

impl ArtCache {
    /// Start the artwork cache and bind its loopback HTTP/1.1 server on `127.0.0.1:0`.
    pub async fn start(
        dir: PathBuf,
        max_bytes: u64,
        max_concurrency: usize,
        client: HttpClient,
    ) -> Result<(Self, tokio::task::JoinHandle<()>)> {
        std::fs::create_dir_all(&dir)?;

        let listener = TcpListener::bind("127.0.0.1:0").await?;
        let base_url = format!("http://{}", listener.local_addr()?);

        let cache = Self {
            inner: Arc::new(ArtCacheInner {
                dir,
                max_bytes,
                client,
                semaphore: Semaphore::new(max_concurrency.max(1)),
                in_flight: Mutex::new(HashMap::new()),
                lru_running: AtomicBool::new(false),
                last_lru_sweep: std::sync::Mutex::new(None),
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
            && let Some(decoded) = percent_decode_utf8(encoded)
        {
            return decoded;
        }
        input.to_string()
    }

    /// Build a loopback proxy URL for an allowlisted remote HTTPS artwork URL.
    pub fn proxy_url(&self, remote: &str) -> Option<String> {
        let unwrapped = Self::unwrap_proxy_url(remote);
        validate_art_url(&unwrapped).ok()?;
        let encoded = percent_encode_unreserved(&unwrapped);
        Some(format!("{}/art?u={encoded}", self.inner.base_url))
    }

    /// Recursively rewrite allowlisted remote image URLs in JSON payloads (`thumb`, `avatar`, etc.).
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
        validate_art_url(&candidate)?;
        let normalized: &str = &candidate;
        let key = sha1_hex(normalized.as_bytes());
        let path = self.inner.dir.join(&key);

        if path.is_file() {
            return Ok(path);
        }

        // Singleflight using watch::channel so waiters never miss completion signals.
        let done_tx = loop {
            let existing = {
                let mut map = self.inner.in_flight.lock().await;
                if let Some(rx) = map.get(&key) {
                    Err(rx.clone())
                } else {
                    let (tx, rx) = watch::channel(false);
                    map.insert(key.clone(), rx);
                    Ok(tx)
                }
            };
            match existing {
                Ok(tx) => break tx,
                Err(mut rx) => {
                    let _ = rx.wait_for(|&done| done).await;
                    if path.is_file() {
                        return Ok(path);
                    }
                }
            }
        };

        let fetch_result = self.download_and_store(normalized, &path).await;
        self.inner.in_flight.lock().await.remove(&key);
        let _ = done_tx.send(true);

        fetch_result?;
        self.maybe_schedule_lru_sweep();
        Ok(path)
    }

    fn maybe_schedule_lru_sweep(&self) {
        {
            let guard = self
                .inner
                .last_lru_sweep
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            if guard.is_some_and(|t| t.elapsed() < LRU_SWEEP_INTERVAL) {
                return;
            }
        }
        if self
            .inner
            .lru_running
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }
        let cache = self.clone();
        tokio::spawn(async move {
            let dir = cache.inner.dir.clone();
            let max_bytes = cache.inner.max_bytes;
            let _ =
                tokio::task::spawn_blocking(move || enforce_lru_budget_sync(&dir, max_bytes)).await;
            *cache
                .inner
                .last_lru_sweep
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner) = Some(Instant::now());
            cache.inner.lru_running.store(false, Ordering::Release);
        });
    }

    /// Clear all cached artwork files.
    pub async fn clear(&self) -> Result<u64> {
        let dir = self.inner.dir.clone();
        let removed = tokio::task::spawn_blocking(move || -> std::io::Result<u64> {
            let mut count = 0_u64;
            for entry in std::fs::read_dir(&dir)?.flatten() {
                if entry.file_type().is_ok_and(|t| t.is_file())
                    && std::fs::remove_file(entry.path()).is_ok()
                {
                    count += 1;
                }
            }
            Ok(count)
        })
        .await
        .map_err(|e| SwampboxError::new(ErrorCode::ArtFailed, format!("art clear join: {e}")))??;
        Ok(removed)
    }

    async fn download_and_store(&self, url: &str, path: &Path) -> Result<()> {
        let err = |msg: String| SwampboxError::new(ErrorCode::ArtFailed, msg);
        let _permit = self
            .inner
            .semaphore
            .acquire()
            .await
            .map_err(|_| err("semaphore closed".into()))?;

        let resp = self
            .inner
            .client
            .get(url)
            .timeout(FETCH_TIMEOUT)
            .max_bytes(MAX_ART_BYTES)
            .header("User-Agent", format!("Swampbox/{}", swampbox_core::VERSION))
            .send()
            .await
            .map_err(|e| err(format!("fetch failed: {e}")))?;

        if !resp.is_success() {
            return Err(err(format!("upstream HTTP {}", resp.status)));
        }
        if resp.body.is_empty() || resp.body.len() > MAX_ART_BYTES {
            return Err(err("artwork body invalid size".into()));
        }

        let tmp = path.with_extension("tmp");
        let dst = path.to_path_buf();
        let bytes = resp.body;
        tokio::task::spawn_blocking(move || -> std::io::Result<()> {
            std::fs::write(&tmp, &bytes)?;
            std::fs::rename(&tmp, &dst)
        })
        .await
        .map_err(|e| err(format!("write join: {e}")))??;
        Ok(())
    }
}

fn enforce_lru_budget_sync(dir: &Path, max_bytes: u64) -> std::io::Result<()> {
    let mut files: Vec<(PathBuf, u64, SystemTime)> = Vec::new();
    let mut total = 0_u64;

    for entry in std::fs::read_dir(dir)? {
        let Ok(entry) = entry else { continue };
        let Ok(meta) = entry.metadata() else { continue };
        if !meta.is_file() {
            continue;
        }
        let len = meta.len();
        total = total.saturating_add(len);
        files.push((
            entry.path(),
            len,
            meta.modified().unwrap_or(SystemTime::UNIX_EPOCH),
        ));
    }

    if total <= max_bytes {
        return Ok(());
    }

    files.sort_by_key(|(_, _, mtime)| *mtime);
    let target = (max_bytes * 8) / 10;
    for (path, len, _) in files {
        if total <= target {
            break;
        }
        if std::fs::remove_file(&path).is_ok() {
            total = total.saturating_sub(len);
        }
    }
    Ok(())
}

pub fn validate_art_url(raw: &str) -> Result<()> {
    let host = extract_https_host(raw)
        .ok_or_else(|| SwampboxError::new(ErrorCode::ArtForbidden, "invalid or non-https url"))?;
    if !ART_ALLOWED_HOSTS
        .iter()
        .any(|allowed| allowed.eq_ignore_ascii_case(host))
    {
        return Err(SwampboxError::new(
            ErrorCode::ArtForbidden,
            format!("host not allowed: {host}"),
        ));
    }
    Ok(())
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
    let _ = stream.set_nodelay(true);
    let mut reader = BufReader::new(&mut stream);
    let mut req_line = String::new();
    let mut header_line = String::new();

    loop {
        req_line.clear();
        let n = match tokio::time::timeout(Duration::from_secs(30), reader.read_line(&mut req_line))
            .await
        {
            Ok(res) => res?,
            Err(_) => return Ok(()),
        };
        if n == 0 {
            return Ok(());
        }

        let mut close_after = req_line.contains("HTTP/1.0");
        for _ in 0..64 {
            header_line.clear();
            let hn = reader.read_line(&mut header_line).await?;
            if hn == 0 || header_line == "\r\n" || header_line == "\n" {
                break;
            }
            if let Some((k, v)) = header_line.split_once(':')
                && k.trim().eq_ignore_ascii_case("connection")
                && v.to_ascii_lowercase().contains("close")
            {
                close_after = true;
            }
        }

        let mut parts = req_line.split_whitespace();
        let method = parts.next().unwrap_or("");
        let target = parts.next().unwrap_or("");
        let conn_hdr = if close_after { "close" } else { "keep-alive" };

        if method != "GET" && method != "HEAD" {
            write_http_error(reader.get_mut(), 405, "Method Not Allowed", conn_hdr).await?;
        } else if let Some(raw_query) = target.strip_prefix("/art?u=") {
            if let Some(decoded_url) = percent_decode_utf8(raw_query) {
                match cache.fetch_to_disk(&decoded_url).await {
                    Ok(path) => match tokio::task::spawn_blocking(move || std::fs::read(&path))
                        .await
                        .ok()
                        .and_then(std::result::Result::ok)
                    {
                        Some(bytes) => {
                            let ctype = sniff_content_type(&bytes);
                            let header = format!(
                                "HTTP/1.1 200 OK\r\nContent-Type: {ctype}\r\nContent-Length: {}\r\nCache-Control: public, max-age=86400\r\nConnection: {conn_hdr}\r\n\r\n",
                                bytes.len()
                            );
                            let socket = reader.get_mut();
                            socket.write_all(header.as_bytes()).await?;
                            if method == "GET" {
                                socket.write_all(&bytes).await?;
                            }
                            socket.flush().await?;
                        }
                        None => {
                            write_http_error(reader.get_mut(), 500, "Read Error", conn_hdr).await?;
                        }
                    },
                    Err(e) if e.code() == ErrorCode::ArtForbidden => {
                        write_http_error(reader.get_mut(), 403, "Forbidden", conn_hdr).await?;
                    }
                    Err(_) => {
                        write_http_error(reader.get_mut(), 502, "Bad Gateway", conn_hdr).await?;
                    }
                }
            } else {
                write_http_error(reader.get_mut(), 400, "Bad Request", conn_hdr).await?;
            }
        } else {
            write_http_error(reader.get_mut(), 404, "Not Found", conn_hdr).await?;
        }

        if close_after {
            return Ok(());
        }
    }
}

async fn write_http_error(
    socket: &mut TcpStream,
    status: u16,
    reason: &str,
    conn_hdr: &str,
) -> std::io::Result<()> {
    let resp = format!(
        "HTTP/1.1 {status} {reason}\r\nContent-Length: 0\r\nConnection: {conn_hdr}\r\n\r\n"
    );
    socket.write_all(resp.as_bytes()).await?;
    socket.flush().await
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::test_util::TempDir;
    use serde_json::json;

    #[test]
    fn rejects_non_https_and_untrusted_hosts() {
        assert!(validate_art_url("https://lh3.googleusercontent.com/abc=w544-h544").is_ok());
        assert!(validate_art_url("http://lh3.googleusercontent.com/abc").is_err());
        assert!(validate_art_url("https://evil.example.com/tracker.png").is_err());
        assert!(validate_art_url("file:///etc/passwd").is_err());
    }

    #[test]
    fn rewrites_allowed_thumbs_and_serves_cached_art() {
        crate::test_util::block_on(async {
            let tmp = TempDir::new();
            let client = HttpClient::new();
            let (cache, handle) =
                ArtCache::start(tmp.path().to_path_buf(), 1024 * 1024, 2, client.clone())
                    .await
                    .unwrap();

            let remote = "https://lh3.googleusercontent.com/test-cover=w240-h240";
            let key = sha1_hex(remote.as_bytes());
            let fake_png = [0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A];
            std::fs::write(tmp.path().join(&key), fake_png).unwrap();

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

            let resp = client.get(proxied).send().await.unwrap();
            assert_eq!(resp.status, 200);
            assert_eq!(resp.header("content-type"), Some("image/png"));
            assert_eq!(resp.body.as_slice(), &fake_png);

            let disk_path = cache.fetch_to_disk(proxied).await.unwrap();
            assert_eq!(disk_path, tmp.path().join(&key));

            handle.abort();
        });
    }
}
