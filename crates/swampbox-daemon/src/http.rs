use std::collections::HashMap;
use std::fmt;
use std::io::Read as _;
use std::net::{IpAddr, SocketAddr};
use std::path::PathBuf;
use std::pin::Pin;
use std::sync::{Arc, Mutex, OnceLock};
use std::task::{Context, Poll};
use std::time::{Duration, Instant};

use flate2::read::GzDecoder;
use rustls::pki_types::{CertificateDer, ServerName};
use rustls::{ClientConfig, RootCertStore};
use serde::Serialize;
use serde::de::DeserializeOwned;
use tokio::io::{
    AsyncBufReadExt, AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt, BufReader, ReadBuf,
};
use tokio::net::TcpStream;
use tokio_rustls::TlsConnector;
use tokio_rustls::client::TlsStream;

const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);
const POOL_IDLE_TTL: Duration = Duration::from_secs(90);
const POOL_MAX_PER_HOST: usize = 8;
const POOL_MAX_TOTAL: usize = 24;
const DNS_CACHE_TTL: Duration = Duration::from_secs(120);
const MAX_REDIRECTS: usize = 10;
const MAX_HEADERS: usize = 128;
const MAX_HEADER_LINE_BYTES: usize = 16 * 1024;

const SYSTEM_CA_BUNDLE_PATHS: &[&str] = &[
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/etc/ssl/ca-bundle.pem",
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    "/etc/ssl/cert.pem",
];

fn load_linux_root_certs() -> RootCertStore {
    let mut roots = RootCertStore::empty();
    let mut paths: Vec<PathBuf> = Vec::new();
    if let Ok(env_file) = std::env::var("SSL_CERT_FILE")
        && !env_file.is_empty()
    {
        paths.push(PathBuf::from(env_file));
    }
    for p in SYSTEM_CA_BUNDLE_PATHS {
        paths.push(PathBuf::from(p));
    }

    for path in paths {
        if let Ok(pem) = std::fs::read_to_string(&path) {
            let loaded = parse_pem_certs(&pem, &mut roots);
            if loaded > 0 {
                return roots;
            }
        }
    }

    if let Ok(entries) = std::fs::read_dir("/etc/ssl/certs") {
        for entry in entries.flatten() {
            let p = entry.path();
            if p.extension().is_some_and(|e| e == "pem" || e == "crt")
                && let Ok(pem) = std::fs::read_to_string(&p)
            {
                parse_pem_certs(&pem, &mut roots);
            }
        }
    }
    roots
}

fn parse_pem_certs(pem: &str, roots: &mut RootCertStore) -> usize {
    const BEGIN: &str = "-----BEGIN CERTIFICATE-----";
    const END: &str = "-----END CERTIFICATE-----";
    let mut count = 0usize;
    let mut rest = pem;
    while let Some(start) = rest.find(BEGIN) {
        let after_begin = &rest[start + BEGIN.len()..];
        let Some(end) = after_begin.find(END) else {
            break;
        };
        let body = &after_begin[..end];
        if let Some(der) = decode_base64(body)
            && roots.add(CertificateDer::from(der)).is_ok()
        {
            count += 1;
        }
        rest = &after_begin[end + END.len()..];
    }
    count
}

fn decode_base64(input: &str) -> Option<Vec<u8>> {
    let mut out = Vec::with_capacity(input.len() * 3 / 4);
    let mut acc: u32 = 0;
    let mut bits: u32 = 0;
    for b in input.bytes() {
        let val: u32 = match b {
            b'A'..=b'Z' => u32::from(b - b'A'),
            b'a'..=b'z' => u32::from(b - b'a') + 26,
            b'0'..=b'9' => u32::from(b - b'0') + 52,
            b'+' => 62,
            b'/' => 63,
            b'=' | b'\r' | b'\n' | b' ' | b'\t' => continue,
            _ => return None,
        };
        acc = (acc << 6) | val;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push(((acc >> bits) & 0xFF) as u8);
        }
    }
    Some(out)
}

enum RawStream {
    Plain(TcpStream),
    Tls(Box<TlsStream<TcpStream>>),
}

impl RawStream {
    /// Non-blocking liveness probe for idle pooled connections using `MSG_PEEK` so we never
    /// consume unread bytes (e.g. TLS 1.3 post-handshake `NewSessionTicket` records).
    #[allow(unsafe_code)]
    fn is_idle_alive(&self) -> bool {
        use std::os::fd::AsRawFd;

        let (fd, is_tls) = match self {
            Self::Plain(s) => (s.as_raw_fd(), false),
            Self::Tls(s) => (s.get_ref().0.as_raw_fd(), true),
        };
        let mut byte: u8 = 0;
        let n = unsafe {
            libc::recv(
                fd,
                (&raw mut byte).cast::<libc::c_void>(),
                1,
                libc::MSG_PEEK | libc::MSG_DONTWAIT,
            )
        };
        if n == 0 {
            // Peer sent TCP FIN.
            return false;
        }
        if n > 0 {
            // On TLS, post-handshake records (like TLS 1.3 NewSessionTicket) are normal and must
            // remain intact for rustls to process; if it is a close_notify alert, `send_on_pool`
            // retries cleanly on a fresh connection. On plain HTTP/1.1, unsolicited bytes on an
            // idle socket mean framing desync or unexpected data.
            return is_tls;
        }
        std::io::Error::last_os_error().kind() == std::io::ErrorKind::WouldBlock
    }
}

impl AsyncRead for RawStream {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        match self.get_mut() {
            Self::Plain(s) => Pin::new(s).poll_read(cx, buf),
            Self::Tls(s) => Pin::new(&mut **s).poll_read(cx, buf),
        }
    }
}

impl AsyncWrite for RawStream {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        match self.get_mut() {
            Self::Plain(s) => Pin::new(s).poll_write(cx, buf),
            Self::Tls(s) => Pin::new(&mut **s).poll_write(cx, buf),
        }
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        match self.get_mut() {
            Self::Plain(s) => Pin::new(s).poll_flush(cx),
            Self::Tls(s) => Pin::new(&mut **s).poll_flush(cx),
        }
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        match self.get_mut() {
            Self::Plain(s) => Pin::new(s).poll_shutdown(cx),
            Self::Tls(s) => Pin::new(&mut **s).poll_shutdown(cx),
        }
    }
}

type Conn = BufReader<RawStream>;
type PoolKey = (bool, String, u16);
type DnsCache = HashMap<(String, u16), (Vec<SocketAddr>, Instant)>;

#[derive(Debug, Clone)]
pub struct HttpError {
    pub message: String,
    pub timeout: bool,
    pub cancelled: bool,
    pub limit_exceeded: bool,
}

impl HttpError {
    fn new(message: impl Into<String>) -> Self {
        Self {
            message: message.into(),
            timeout: false,
            cancelled: false,
            limit_exceeded: false,
        }
    }

    fn timeout(msg: impl Into<String>) -> Self {
        Self {
            message: msg.into(),
            timeout: true,
            cancelled: false,
            limit_exceeded: false,
        }
    }

    fn cancelled() -> Self {
        Self {
            message: "cancelled".to_string(),
            timeout: false,
            cancelled: true,
            limit_exceeded: false,
        }
    }

    fn limit_exceeded() -> Self {
        Self {
            message: "response exceeds size limit".to_string(),
            timeout: false,
            cancelled: false,
            limit_exceeded: true,
        }
    }

    pub fn is_timeout(&self) -> bool {
        self.timeout
    }
}

impl fmt::Display for HttpError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.message)
    }
}

impl std::error::Error for HttpError {}

#[derive(Debug, Clone)]
pub struct HttpResponse {
    pub status: u16,
    pub headers: Vec<(String, String)>,
    pub body: Vec<u8>,
}

impl HttpResponse {
    pub fn is_success(&self) -> bool {
        (200..300).contains(&self.status)
    }

    pub fn header(&self, name: &str) -> Option<&str> {
        self.headers
            .iter()
            .rev()
            .find(|(k, _)| k.eq_ignore_ascii_case(name))
            .map(|(_, v)| v.as_str())
    }

    pub fn headers_all<'a>(&'a self, name: &'a str) -> impl Iterator<Item = &'a str> + 'a {
        self.headers
            .iter()
            .filter(move |(k, _)| k.eq_ignore_ascii_case(name))
            .map(|(_, v)| v.as_str())
    }

    pub fn content_length(&self) -> Option<u64> {
        self.header("content-length")
            .and_then(|v| v.trim().parse::<u64>().ok())
    }

    pub fn text(self) -> std::result::Result<String, std::string::FromUtf8Error> {
        String::from_utf8(self.body)
    }

    pub fn json<T: DeserializeOwned>(&self) -> serde_json::Result<T> {
        serde_json::from_slice(&self.body)
    }
}

#[derive(Debug, Clone)]
pub struct DownloadOutcome {
    pub status: u16,
    pub content_length: Option<u64>,
    pub written: u64,
}

struct HttpInner {
    tls: OnceLock<TlsConnector>,
    pool: Mutex<HashMap<PoolKey, Vec<(Conn, Instant)>>>,
    dns_cache: Mutex<DnsCache>,
}

impl fmt::Debug for HttpInner {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("HttpInner").finish_non_exhaustive()
    }
}

impl HttpInner {
    fn tls_connector(&self) -> TlsConnector {
        self.tls
            .get_or_init(|| {
                let roots = load_linux_root_certs();
                #[allow(deprecated)] // ring avoids aws-lc-rs C/CMake build bloat
                let provider = rustls::crypto::ring::default_provider();
                let mut cfg = ClientConfig::builder_with_provider(Arc::new(provider))
                    .with_safe_default_protocol_versions()
                    .expect("valid TLS protocol versions")
                    .with_root_certificates(roots)
                    .with_no_client_auth();
                cfg.alpn_protocols = vec![b"http/1.1".to_vec()];
                TlsConnector::from(Arc::new(cfg))
            })
            .clone()
    }

    fn take_pooled(&self, key: &PoolKey) -> Option<Conn> {
        let mut pool = self
            .pool
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        let now = Instant::now();
        let entries = pool.get_mut(key)?;
        while let Some((conn, ts)) = entries.pop() {
            if now.duration_since(ts) < POOL_IDLE_TTL && conn.get_ref().is_idle_alive() {
                return Some(conn);
            }
        }
        None
    }

    fn put_pooled(&self, key: PoolKey, conn: Conn) {
        if !conn.buffer().is_empty() {
            return;
        }
        let mut pool = self
            .pool
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        let now = Instant::now();
        pool.retain(|_, list| {
            list.retain(|(_, ts)| now.duration_since(*ts) < POOL_IDLE_TTL);
            !list.is_empty()
        });
        let total: usize = pool.values().map(Vec::len).sum();
        if total >= POOL_MAX_TOTAL {
            return;
        }
        let entries = pool.entry(key).or_default();
        if entries.len() < POOL_MAX_PER_HOST {
            entries.push((conn, now));
        }
    }

    async fn resolve_addrs(&self, host: &str, port: u16) -> Result<Vec<SocketAddr>, HttpError> {
        if let Ok(ip) = host.parse::<IpAddr>() {
            return Ok(vec![SocketAddr::new(ip, port)]);
        }
        let key = (host.to_string(), port);
        {
            let cache = self
                .dns_cache
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            if let Some((addrs, ts)) = cache.get(&key)
                && ts.elapsed() < DNS_CACHE_TTL
                && !addrs.is_empty()
            {
                return Ok(addrs.clone());
            }
        }
        let mut addrs: Vec<SocketAddr> =
            tokio::time::timeout(CONNECT_TIMEOUT, tokio::net::lookup_host((host, port)))
                .await
                .map_err(|_| HttpError::timeout(format!("DNS {host} timed out")))?
                .map_err(|e| HttpError::new(format!("DNS {host}: {e}")))?
                .collect();
        if addrs.is_empty() {
            return Err(HttpError::new(format!("DNS {host}: no addresses")));
        }
        // Prefer IPv4 first so networks without IPv6 routing never stall on v6 attempts.
        addrs.sort_by_key(|a| u8::from(a.is_ipv6()));
        let mut cache = self
            .dns_cache
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if cache.len() >= 64 {
            cache.retain(|_, (_, ts)| ts.elapsed() < DNS_CACHE_TTL);
        }
        cache.insert(key, (addrs.clone(), Instant::now()));
        Ok(addrs)
    }

    async fn connect(&self, https: bool, host: &str, port: u16) -> Result<Conn, HttpError> {
        let addrs = self.resolve_addrs(host, port).await?;
        let tcp = tokio::time::timeout(CONNECT_TIMEOUT, TcpStream::connect(addrs.as_slice()))
            .await
            .map_err(|_| HttpError::timeout(format!("connect {host}:{port} timed out")))?
            .map_err(|e| HttpError::new(format!("connect {host}:{port}: {e}")))?;
        let _ = tcp.set_nodelay(true);

        if https {
            let server_name = match host.parse::<IpAddr>() {
                Ok(ip) => ServerName::IpAddress(ip.into()),
                Err(_) => ServerName::try_from(host.to_string())
                    .map_err(|e| HttpError::new(format!("invalid TLS host {host}: {e}")))?,
            };
            let tls = tokio::time::timeout(
                CONNECT_TIMEOUT,
                self.tls_connector().connect(server_name, tcp),
            )
            .await
            .map_err(|_| HttpError::timeout(format!("TLS handshake {host} timed out")))?
            .map_err(|e| HttpError::new(format!("TLS handshake {host}: {e}")))?;
            Ok(BufReader::with_capacity(
                16 * 1024,
                RawStream::Tls(Box::new(tls)),
            ))
        } else {
            Ok(BufReader::with_capacity(16 * 1024, RawStream::Plain(tcp)))
        }
    }
}

#[derive(Clone, Debug)]
pub struct HttpClient {
    inner: Arc<HttpInner>,
}

impl Default for HttpClient {
    fn default() -> Self {
        Self::new()
    }
}

impl HttpClient {
    pub fn new() -> Self {
        Self {
            inner: Arc::new(HttpInner {
                tls: OnceLock::new(),
                pool: Mutex::new(HashMap::new()),
                dns_cache: Mutex::new(HashMap::new()),
            }),
        }
    }

    pub fn get(&self, url: impl Into<String>) -> HttpRequest {
        HttpRequest {
            client: self.clone(),
            url: url.into(),
            is_post: false,
            headers: Vec::new(),
            body: Vec::new(),
            timeout: Duration::from_secs(20),
            max_bytes: None,
        }
    }

    pub fn post(&self, url: impl Into<String>) -> HttpRequest {
        HttpRequest {
            client: self.clone(),
            url: url.into(),
            is_post: true,
            headers: Vec::new(),
            body: Vec::new(),
            timeout: Duration::from_secs(20),
            max_bytes: None,
        }
    }

    /// No-op hook retained for caller API compatibility; native Tokio futures cancel immediately.
    pub fn wakeup(&self) {}
}

pub struct HttpRequest {
    client: HttpClient,
    url: String,
    is_post: bool,
    headers: Vec<(String, String)>,
    body: Vec<u8>,
    timeout: Duration,
    max_bytes: Option<usize>,
}

impl fmt::Debug for HttpRequest {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("HttpRequest")
            .field("url", &self.url)
            .field("is_post", &self.is_post)
            .finish_non_exhaustive()
    }
}

impl HttpRequest {
    #[must_use]
    pub fn timeout(mut self, dur: Duration) -> Self {
        self.timeout = dur;
        self
    }

    #[must_use]
    pub fn header(mut self, name: impl Into<String>, value: impl Into<String>) -> Self {
        self.headers.push((name.into(), value.into()));
        self
    }

    #[must_use]
    pub fn body(mut self, body: impl Into<Vec<u8>>) -> Self {
        self.body = body.into();
        self
    }

    pub fn json<T: Serialize>(mut self, val: &T) -> Result<Self, HttpError> {
        self.body =
            serde_json::to_vec(val).map_err(|e| HttpError::new(format!("serialize json: {e}")))?;
        Ok(self)
    }

    #[must_use]
    pub fn max_bytes(mut self, limit: usize) -> Self {
        self.max_bytes = Some(limit);
        self
    }

    pub async fn send(self) -> Result<HttpResponse, HttpError> {
        let timeout = self.timeout;
        tokio::time::timeout(timeout, self.send_memory_inner())
            .await
            .map_err(|_| HttpError::timeout("HTTP request timed out"))?
    }

    pub async fn send_cancellable<F>(self, cancel_fn: F) -> Result<HttpResponse, HttpError>
    where
        F: Fn() -> bool + Send + 'static,
    {
        if cancel_fn() {
            return Err(HttpError::cancelled());
        }
        let resp = self.send().await?;
        if cancel_fn() {
            return Err(HttpError::cancelled());
        }
        Ok(resp)
    }

    pub async fn download_to_file<F>(
        self,
        path: PathBuf,
        max_bytes: u64,
        cancel_fn: F,
    ) -> Result<DownloadOutcome, HttpError>
    where
        F: Fn() -> bool + Send + 'static,
    {
        let timeout = self.timeout;
        tokio::time::timeout(timeout, self.download_inner(path, max_bytes, cancel_fn))
            .await
            .map_err(|_| HttpError::timeout("HTTP download timed out"))?
    }

    async fn open_response(
        &self,
        accept_gzip: bool,
    ) -> Result<(Conn, PoolKey, u16, Vec<(String, String)>), HttpError> {
        let mut cur_url = self.url.clone();
        let mut is_post = self.is_post;
        let mut headers = self.headers.clone();
        let mut body = self.body.clone();

        for _ in 0..=MAX_REDIRECTS {
            let parsed = parse_http_url(&cur_url)?;
            let key = (parsed.https, parsed.host.clone(), parsed.port);
            let req_bytes = build_request_bytes(&parsed, is_post, &headers, &body, accept_gzip);

            let (conn, status, resp_headers) =
                send_on_pool(&self.client.inner, &key, &req_bytes).await?;

            if matches!(status, 301 | 302 | 303 | 307 | 308)
                && let Some(loc) = find_header(&resp_headers, "location")
            {
                let next_url = resolve_redirect(&parsed, loc);
                let next_parsed = parse_http_url(&next_url)?;
                if !next_parsed.host.eq_ignore_ascii_case(&parsed.host) {
                    headers.retain(|(k, _)| {
                        !k.eq_ignore_ascii_case("cookie")
                            && !k.eq_ignore_ascii_case("authorization")
                    });
                }
                if matches!(status, 301..=303) {
                    is_post = false;
                    body.clear();
                }
                drop(conn);
                cur_url = next_url;
                continue;
            }

            return Ok((conn, key, status, resp_headers));
        }

        Err(HttpError::new("too many redirects"))
    }

    async fn send_memory_inner(self) -> Result<HttpResponse, HttpError> {
        let (mut conn, key, status, headers) = self.open_response(true).await?;
        let framing = response_framing(status, &headers);
        if let (Some(lim), BodyFraming::ContentLength(cl)) = (self.max_bytes, framing)
            && cl > lim as u64
        {
            return Err(HttpError::limit_exceeded());
        }

        let mut raw_body = Vec::new();
        let reusable = read_body_memory(&mut conn, framing, self.max_bytes, &mut raw_body).await?;
        if reusable && !header_has_token(&headers, "connection", "close") {
            self.client.inner.put_pooled(key, conn);
        }

        let body = if header_has_token(&headers, "content-encoding", "gzip") && !raw_body.is_empty()
        {
            decompress_gzip(&raw_body, self.max_bytes)?
        } else {
            raw_body
        };

        Ok(HttpResponse {
            status,
            headers,
            body,
        })
    }

    async fn download_inner<F>(
        self,
        path: PathBuf,
        max_bytes: u64,
        cancel_fn: F,
    ) -> Result<DownloadOutcome, HttpError>
    where
        F: Fn() -> bool,
    {
        if cancel_fn() {
            return Err(HttpError::cancelled());
        }
        let (mut conn, key, status, headers) = self.open_response(false).await?;
        let content_length =
            find_header(&headers, "content-length").and_then(|v| v.trim().parse::<u64>().ok());

        if !(200..300).contains(&status) {
            return Ok(DownloadOutcome {
                status,
                content_length,
                written: 0,
            });
        }
        if max_bytes > 0 && content_length.is_some_and(|cl| cl > max_bytes) {
            return Err(HttpError::limit_exceeded());
        }

        let mut file = std::io::BufWriter::new(
            std::fs::File::create(&path)
                .map_err(|e| HttpError::new(format!("create part file: {e}")))?,
        );

        let framing = response_framing(status, &headers);
        let (written, reusable) =
            read_body_to_file(&mut conn, framing, max_bytes, &cancel_fn, &mut file).await?;
        std::io::Write::flush(&mut file)
            .map_err(|e| HttpError::new(format!("flush part file: {e}")))?;
        drop(file);

        if reusable && !header_has_token(&headers, "connection", "close") {
            self.client.inner.put_pooled(key, conn);
        }

        Ok(DownloadOutcome {
            status,
            content_length,
            written,
        })
    }
}

#[derive(Debug, Clone)]
struct ParsedUrl {
    https: bool,
    host: String,
    port: u16,
    path_and_query: String,
}

fn parse_http_url(raw: &str) -> Result<ParsedUrl, HttpError> {
    let (https, rest) = if let Some(r) = raw.strip_prefix("https://") {
        (true, r)
    } else if let Some(r) = raw.strip_prefix("http://") {
        (false, r)
    } else {
        return Err(HttpError::new(format!("unsupported URL scheme: {raw}")));
    };

    let rest = rest.split('#').next().unwrap_or(rest);
    let (authority, path_and_query) = match rest.find(['/', '?']) {
        Some(idx) => {
            let tail = &rest[idx..];
            let pq = if tail.starts_with('?') {
                format!("/{tail}")
            } else {
                tail.to_string()
            };
            (&rest[..idx], pq)
        }
        None => (rest, "/".to_string()),
    };

    if authority.is_empty() || authority.contains('@') {
        return Err(HttpError::new(format!("invalid URL authority: {raw}")));
    }

    let default_port = if https { 443 } else { 80 };
    let (host, port) = if let Some(bracketed) = authority.strip_prefix('[') {
        let (h, after) = bracketed
            .split_once(']')
            .ok_or_else(|| HttpError::new("unclosed IPv6 host"))?;
        let p = match after.strip_prefix(':') {
            Some(ps) => ps
                .parse::<u16>()
                .map_err(|_| HttpError::new("invalid port"))?,
            None if after.is_empty() => default_port,
            None => return Err(HttpError::new("invalid IPv6 authority")),
        };
        (h.to_string(), p)
    } else if let Some((h, ps)) = authority.rsplit_once(':') {
        let p = ps
            .parse::<u16>()
            .map_err(|_| HttpError::new("invalid port"))?;
        (h.to_string(), p)
    } else {
        (authority.to_string(), default_port)
    };

    if host.is_empty() {
        return Err(HttpError::new("empty host"));
    }

    Ok(ParsedUrl {
        https,
        host,
        port,
        path_and_query,
    })
}

fn resolve_redirect(base: &ParsedUrl, location: &str) -> String {
    let loc = location.trim();
    if loc.starts_with("https://") || loc.starts_with("http://") {
        return loc.to_string();
    }
    let scheme = if base.https { "https" } else { "http" };
    if let Some(after) = loc.strip_prefix("//") {
        return format!("{scheme}://{after}");
    }
    let host_port = if (base.https && base.port == 443) || (!base.https && base.port == 80) {
        base.host.clone()
    } else {
        format!("{}:{}", base.host, base.port)
    };
    if loc.starts_with('/') {
        format!("{scheme}://{host_port}{loc}")
    } else {
        let dir = base
            .path_and_query
            .split('?')
            .next()
            .unwrap_or("/")
            .rsplit_once('/')
            .map_or("", |(d, _)| d);
        format!("{scheme}://{host_port}{dir}/{loc}")
    }
}

fn build_request_bytes(
    url: &ParsedUrl,
    is_post: bool,
    headers: &[(String, String)],
    body: &[u8],
    accept_gzip: bool,
) -> Vec<u8> {
    let method = if is_post { "POST" } else { "GET" };
    let mut buf = Vec::with_capacity(256 + body.len());
    let _ = std::io::Write::write_fmt(
        &mut buf,
        format_args!("{method} {} HTTP/1.1\r\n", url.path_and_query),
    );
    if (url.https && url.port == 443) || (!url.https && url.port == 80) {
        let _ = std::io::Write::write_fmt(&mut buf, format_args!("Host: {}\r\n", url.host));
    } else {
        let _ = std::io::Write::write_fmt(
            &mut buf,
            format_args!("Host: {}:{}\r\n", url.host, url.port),
        );
    }

    let mut has_accept_enc = false;
    let mut has_connection = false;
    let mut has_content_len = false;
    for (k, v) in headers {
        if k.eq_ignore_ascii_case("host") {
            continue;
        }
        if k.eq_ignore_ascii_case("accept-encoding") {
            has_accept_enc = true;
        } else if k.eq_ignore_ascii_case("connection") {
            has_connection = true;
        } else if k.eq_ignore_ascii_case("content-length") {
            has_content_len = true;
        }
        let _ = std::io::Write::write_fmt(&mut buf, format_args!("{k}: {v}\r\n"));
    }
    if accept_gzip && !has_accept_enc {
        buf.extend_from_slice(b"Accept-Encoding: gzip\r\n");
    }
    if !has_connection {
        buf.extend_from_slice(b"Connection: keep-alive\r\n");
    }
    if is_post && !has_content_len {
        let _ =
            std::io::Write::write_fmt(&mut buf, format_args!("Content-Length: {}\r\n", body.len()));
    }
    buf.extend_from_slice(b"\r\n");
    buf.extend_from_slice(body);
    buf
}

async fn send_on_pool(
    inner: &HttpInner,
    key: &PoolKey,
    req_bytes: &[u8],
) -> Result<(Conn, u16, Vec<(String, String)>), HttpError> {
    while let Some(mut conn) = inner.take_pooled(key) {
        if let Ok((status, headers)) = write_and_read_head(&mut conn, req_bytes).await {
            return Ok((conn, status, headers));
        }
    }

    let mut conn = inner.connect(key.0, &key.1, key.2).await?;
    let (status, headers) = write_and_read_head(&mut conn, req_bytes).await?;
    Ok((conn, status, headers))
}

async fn write_and_read_head(
    conn: &mut Conn,
    req_bytes: &[u8],
) -> Result<(u16, Vec<(String, String)>), HttpError> {
    conn.get_mut()
        .write_all(req_bytes)
        .await
        .map_err(|e| HttpError::new(format!("write request: {e}")))?;
    conn.get_mut()
        .flush()
        .await
        .map_err(|e| HttpError::new(format!("flush request: {e}")))?;

    loop {
        let status_line = read_header_line(conn).await?;
        if status_line.is_empty() {
            return Err(HttpError::new("unexpected EOF reading status line"));
        }
        let status = status_line
            .split_whitespace()
            .nth(1)
            .and_then(|s| s.parse::<u16>().ok())
            .ok_or_else(|| HttpError::new(format!("malformed status line: {status_line}")))?;

        let mut headers = Vec::new();
        for _ in 0..MAX_HEADERS {
            let line = read_header_line(conn).await?;
            if line.is_empty() {
                break;
            }
            if let Some((k, v)) = line.split_once(':') {
                headers.push((k.trim().to_ascii_lowercase(), v.trim().to_string()));
            }
        }

        // Skip 1xx interim responses (e.g. 100 Continue).
        if (100..200).contains(&status) {
            continue;
        }
        return Ok((status, headers));
    }
}

async fn read_header_line(conn: &mut Conn) -> Result<String, HttpError> {
    let mut line = Vec::new();
    let n = conn
        .read_until(b'\n', &mut line)
        .await
        .map_err(|e| HttpError::new(format!("read header: {e}")))?;
    if n == 0 {
        return Ok(String::new());
    }
    if line.len() > MAX_HEADER_LINE_BYTES {
        return Err(HttpError::new("response header line too large"));
    }
    while matches!(line.last(), Some(b'\r' | b'\n')) {
        line.pop();
    }
    Ok(String::from_utf8_lossy(&line).into_owned())
}

#[derive(Clone, Copy)]
enum BodyFraming {
    Empty,
    Chunked,
    ContentLength(u64),
    UntilEof,
}

fn response_framing(status: u16, headers: &[(String, String)]) -> BodyFraming {
    if matches!(status, 204 | 304) {
        return BodyFraming::Empty;
    }
    if header_has_token(headers, "transfer-encoding", "chunked") {
        return BodyFraming::Chunked;
    }
    if let Some(cl) = find_header(headers, "content-length").and_then(|v| v.trim().parse().ok()) {
        return BodyFraming::ContentLength(cl);
    }
    BodyFraming::UntilEof
}

fn find_header<'a>(headers: &'a [(String, String)], name: &str) -> Option<&'a str> {
    headers
        .iter()
        .rev()
        .find(|(k, _)| k.eq_ignore_ascii_case(name))
        .map(|(_, v)| v.as_str())
}

fn header_has_token(headers: &[(String, String)], name: &str, token: &str) -> bool {
    headers
        .iter()
        .filter(|(k, _)| k.eq_ignore_ascii_case(name))
        .any(|(_, v)| {
            v.split(',')
                .any(|part| part.trim().eq_ignore_ascii_case(token))
        })
}

async fn read_body_memory(
    conn: &mut Conn,
    framing: BodyFraming,
    max_bytes: Option<usize>,
    out: &mut Vec<u8>,
) -> Result<bool, HttpError> {
    match framing {
        BodyFraming::Empty => Ok(true),
        BodyFraming::ContentLength(cl) => {
            let len = usize::try_from(cl).map_err(|_| HttpError::limit_exceeded())?;
            if max_bytes.is_some_and(|lim| len > lim) {
                return Err(HttpError::limit_exceeded());
            }
            out.reserve(len.min(64 * 1024));
            let mut limited = conn.take(cl);
            limited
                .read_to_end(out)
                .await
                .map_err(|e| HttpError::new(format!("read body: {e}")))?;
            if out.len() != len {
                return Err(HttpError::new("unexpected EOF reading body"));
            }
            Ok(true)
        }
        BodyFraming::Chunked => {
            read_chunked(conn, |chunk| {
                if max_bytes.is_some_and(|lim| out.len().saturating_add(chunk.len()) > lim) {
                    return Err(HttpError::limit_exceeded());
                }
                out.extend_from_slice(chunk);
                Ok(())
            })
            .await?;
            Ok(true)
        }
        BodyFraming::UntilEof => {
            let mut scratch = vec![0u8; 16 * 1024];
            loop {
                let n = conn
                    .read(&mut scratch)
                    .await
                    .map_err(|e| HttpError::new(format!("read body: {e}")))?;
                if n == 0 {
                    break;
                }
                if max_bytes.is_some_and(|lim| out.len().saturating_add(n) > lim) {
                    return Err(HttpError::limit_exceeded());
                }
                out.extend_from_slice(&scratch[..n]);
            }
            Ok(false)
        }
    }
}

async fn read_body_to_file<F, W>(
    conn: &mut Conn,
    framing: BodyFraming,
    max_bytes: u64,
    cancel_fn: &F,
    file: &mut W,
) -> Result<(u64, bool), HttpError>
where
    F: Fn() -> bool,
    W: std::io::Write,
{
    let mut written: u64 = 0;
    let mut scratch = vec![0u8; 16 * 1024];

    match framing {
        BodyFraming::Empty => Ok((0, true)),
        BodyFraming::ContentLength(mut remaining) => {
            while remaining > 0 {
                if cancel_fn() {
                    return Err(HttpError::cancelled());
                }
                let want = scratch.len().min(remaining as usize);
                let n = conn
                    .read(&mut scratch[..want])
                    .await
                    .map_err(|e| HttpError::new(format!("read stream: {e}")))?;
                if n == 0 {
                    break;
                }
                if max_bytes > 0 && written.saturating_add(n as u64) > max_bytes {
                    return Err(HttpError::limit_exceeded());
                }
                file.write_all(&scratch[..n])
                    .map_err(|e| HttpError::new(format!("write part file: {e}")))?;
                written = written.saturating_add(n as u64);
                remaining -= n as u64;
            }
            Ok((written, remaining == 0))
        }
        BodyFraming::Chunked => {
            loop {
                if cancel_fn() {
                    return Err(HttpError::cancelled());
                }
                let size_line = read_header_line(conn).await?;
                let hex = size_line.split(';').next().unwrap_or("").trim();
                let mut chunk_rem = usize::from_str_radix(hex, 16)
                    .map_err(|_| HttpError::new(format!("bad chunk size: {size_line}")))?;
                if chunk_rem == 0 {
                    // Drain optional trailer headers until blank line.
                    while !read_header_line(conn).await?.is_empty() {}
                    break;
                }
                while chunk_rem > 0 {
                    if cancel_fn() {
                        return Err(HttpError::cancelled());
                    }
                    let want = scratch.len().min(chunk_rem);
                    let n = conn
                        .read(&mut scratch[..want])
                        .await
                        .map_err(|e| HttpError::new(format!("read chunk: {e}")))?;
                    if n == 0 {
                        return Err(HttpError::new("unexpected EOF in chunk"));
                    }
                    if max_bytes > 0 && written.saturating_add(n as u64) > max_bytes {
                        return Err(HttpError::limit_exceeded());
                    }
                    file.write_all(&scratch[..n])
                        .map_err(|e| HttpError::new(format!("write part file: {e}")))?;
                    written = written.saturating_add(n as u64);
                    chunk_rem -= n;
                }
                let mut crlf = [0u8; 2];
                conn.read_exact(&mut crlf)
                    .await
                    .map_err(|e| HttpError::new(format!("read chunk crlf: {e}")))?;
            }
            Ok((written, true))
        }
        BodyFraming::UntilEof => {
            loop {
                if cancel_fn() {
                    return Err(HttpError::cancelled());
                }
                let n = conn
                    .read(&mut scratch)
                    .await
                    .map_err(|e| HttpError::new(format!("read stream: {e}")))?;
                if n == 0 {
                    break;
                }
                if max_bytes > 0 && written.saturating_add(n as u64) > max_bytes {
                    return Err(HttpError::limit_exceeded());
                }
                file.write_all(&scratch[..n])
                    .map_err(|e| HttpError::new(format!("write part file: {e}")))?;
                written = written.saturating_add(n as u64);
            }
            Ok((written, false))
        }
    }
}

async fn read_chunked<F>(conn: &mut Conn, mut on_chunk: F) -> Result<(), HttpError>
where
    F: FnMut(&[u8]) -> Result<(), HttpError>,
{
    let mut scratch = vec![0u8; 16 * 1024];
    loop {
        let size_line = read_header_line(conn).await?;
        let hex = size_line.split(';').next().unwrap_or("").trim();
        let mut remaining = usize::from_str_radix(hex, 16)
            .map_err(|_| HttpError::new(format!("bad chunk size: {size_line}")))?;
        if remaining == 0 {
            while !read_header_line(conn).await?.is_empty() {}
            return Ok(());
        }
        while remaining > 0 {
            let want = scratch.len().min(remaining);
            let n = conn
                .read(&mut scratch[..want])
                .await
                .map_err(|e| HttpError::new(format!("read chunk: {e}")))?;
            if n == 0 {
                return Err(HttpError::new("unexpected EOF in chunk"));
            }
            on_chunk(&scratch[..n])?;
            remaining -= n;
        }
        let mut crlf = [0u8; 2];
        conn.read_exact(&mut crlf)
            .await
            .map_err(|e| HttpError::new(format!("read chunk crlf: {e}")))?;
    }
}

fn decompress_gzip(raw: &[u8], max_bytes: Option<usize>) -> Result<Vec<u8>, HttpError> {
    let dec = GzDecoder::new(raw);
    let mut out = Vec::new();
    if let Some(lim) = max_bytes {
        let mut limited = dec.take(lim.saturating_add(1) as u64);
        limited
            .read_to_end(&mut out)
            .map_err(|e| HttpError::new(format!("gzip decode: {e}")))?;
        if out.len() > lim {
            return Err(HttpError::limit_exceeded());
        }
    } else {
        let mut dec = dec;
        dec.read_to_end(&mut out)
            .map_err(|e| HttpError::new(format!("gzip decode: {e}")))?;
    }
    Ok(out)
}

/// Extract the hostname from a strict `https://host[:port]/...` URL (rejects userinfo,
/// whitespace, non-https schemes, and malformed ports).
pub fn extract_https_host(raw: &str) -> Option<&str> {
    let rest = raw.strip_prefix("https://")?;
    let authority = rest.split(['/', '?', '#']).next()?;
    if authority.is_empty()
        || authority.contains('@')
        || authority
            .bytes()
            .any(|b| b.is_ascii_whitespace() || b.is_ascii_control())
    {
        return None;
    }
    let host = match authority.split_once(':') {
        Some((h, port)) => {
            if port.is_empty() || port.parse::<u16>().is_err() {
                return None;
            }
            h
        }
        None => authority,
    };
    (!host.is_empty()).then_some(host)
}

/// Decode `application/x-www-form-urlencoded` key/value pairs (`+` -> space, `%XX` -> UTF-8).
pub fn parse_form_urlencoded(input: &str) -> Vec<(String, String)> {
    input
        .split('&')
        .filter(|part| !part.is_empty())
        .map(|part| {
            let (k, v) = part.split_once('=').unwrap_or((part, ""));
            (decode_form_component(k), decode_form_component(v))
        })
        .collect()
}

/// Percent-encode a string, leaving only RFC 3986 unreserved bytes (`A-Z a-z 0-9 - . _ ~`) raw.
pub fn percent_encode_unreserved(input: &str) -> String {
    const HEX: &[u8; 16] = b"0123456789ABCDEF";
    let mut out = String::with_capacity(input.len());
    for b in input.bytes() {
        if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'.' | b'_' | b'~') {
            out.push(b as char);
        } else {
            out.push('%');
            out.push(HEX[(b >> 4) as usize] as char);
            out.push(HEX[(b & 0x0F) as usize] as char);
        }
    }
    out
}

fn percent_decode_bytes(input: &str) -> Vec<u8> {
    let bytes = input.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'%'
            && i + 2 < bytes.len()
            && let (Some(hi), Some(lo)) = (hex_val(bytes[i + 1]), hex_val(bytes[i + 2]))
        {
            out.push((hi << 4) | lo);
            i += 3;
            continue;
        }
        out.push(bytes[i]);
        i += 1;
    }
    out
}

fn hex_val(b: u8) -> Option<u8> {
    match b {
        b'0'..=b'9' => Some(b - b'0'),
        b'a'..=b'f' => Some(b - b'a' + 10),
        b'A'..=b'F' => Some(b - b'A' + 10),
        _ => None,
    }
}

/// Percent-decode a UTF-8 string strictly (returns `None` on invalid UTF-8).
pub fn percent_decode_utf8(input: &str) -> Option<String> {
    String::from_utf8(percent_decode_bytes(input)).ok()
}

fn decode_form_component(s: &str) -> String {
    let replaced;
    let src = if s.contains('+') {
        replaced = s.replace('+', " ");
        replaced.as_str()
    } else {
        s
    };
    String::from_utf8_lossy(&percent_decode_bytes(src)).into_owned()
}

/// Extract a decoded query parameter value from a URL.
pub fn query_param(url: &str, key: &str) -> Option<String> {
    let (_, after_q) = url.split_once('?')?;
    let query = after_q.split('#').next().unwrap_or(after_q);
    parse_form_urlencoded(query)
        .into_iter()
        .find(|(k, _)| k == key)
        .map(|(_, v)| v)
}

/// Replace an existing query parameter or append a new one, preserving URL structure.
pub fn set_or_append_query_param(
    url: &str,
    key: &str,
    val: &str,
    replace_existing: bool,
) -> String {
    let (without_frag, frag) = match url.split_once('#') {
        Some((a, b)) => (a, Some(b)),
        None => (url, None),
    };
    let enc_key = percent_encode_unreserved(key);
    let enc_val = percent_encode_unreserved(val);

    let out = match without_frag.split_once('?') {
        Some((base, query)) => {
            if replace_existing {
                let mut found = false;
                let mut parts: Vec<String> = Vec::new();
                for part in query.split('&').filter(|p| !p.is_empty()) {
                    let (k, _) = part.split_once('=').unwrap_or((part, ""));
                    if decode_form_component(k) == key {
                        parts.push(format!("{enc_key}={enc_val}"));
                        found = true;
                    } else {
                        parts.push(part.to_string());
                    }
                }
                if !found {
                    parts.push(format!("{enc_key}={enc_val}"));
                }
                format!("{base}?{}", parts.join("&"))
            } else if query.is_empty() {
                format!("{base}?{enc_key}={enc_val}")
            } else {
                format!("{base}?{query}&{enc_key}={enc_val}")
            }
        }
        None => format!("{without_frag}?{enc_key}={enc_val}"),
    };

    match frag {
        Some(f) => format!("{out}#{f}"),
        None => out,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn extracts_https_host_safely() {
        assert_eq!(
            extract_https_host("https://lh3.googleusercontent.com/abc=w544"),
            Some("lh3.googleusercontent.com")
        );
        assert_eq!(
            extract_https_host("https://i.ytimg.com:443/vi/abc/hq.jpg"),
            Some("i.ytimg.com")
        );
        assert_eq!(
            extract_https_host("http://lh3.googleusercontent.com/a"),
            None
        );
        assert_eq!(
            extract_https_host("https://lh3.googleusercontent.com@evil.com/a"),
            None
        );
        assert_eq!(extract_https_host("file:///etc/passwd"), None);
    }

    #[test]
    fn parses_and_updates_query_params() {
        let pairs = parse_form_urlencoded("s=a%2Bb&sp=sig&url=https%3A%2F%2Fexample.com%2Ffoo+bar");
        assert_eq!(pairs[0], ("s".into(), "a+b".into()));
        assert_eq!(pairs[1], ("sp".into(), "sig".into()));
        assert_eq!(
            pairs[2],
            ("url".into(), "https://example.com/foo bar".into())
        );

        let u = "https://rr1.googlevideo.com/videoplayback?itag=251&n=old_n&mime=audio%2Fwebm";
        assert_eq!(query_param(u, "n").as_deref(), Some("old_n"));
        let replaced = set_or_append_query_param(u, "n", "new/n+1", true);
        assert_eq!(
            replaced,
            "https://rr1.googlevideo.com/videoplayback?itag=251&n=new%2Fn%2B1&mime=audio%2Fwebm"
        );
        let with_sig = set_or_append_query_param(&replaced, "sig", "XYZ", false);
        assert!(with_sig.ends_with("&sig=XYZ"));
    }

    #[test]
    fn parses_urls_and_resolves_redirects() {
        let base = parse_http_url("https://music.youtube.com/a/b?x=1").unwrap();
        assert!(base.https);
        assert_eq!(base.host, "music.youtube.com");
        assert_eq!(base.port, 443);
        assert_eq!(base.path_and_query, "/a/b?x=1");
        assert_eq!(
            resolve_redirect(&base, "/c?y=2"),
            "https://music.youtube.com/c?y=2"
        );
        assert_eq!(
            resolve_redirect(&base, "//cdn.example.com/img.jpg"),
            "https://cdn.example.com/img.jpg"
        );
    }

    #[test]
    fn loopback_keepalive_chunked_gzip_redirect_and_limits() {
        crate::test_util::block_on(async {
            use std::sync::atomic::{AtomicUsize, Ordering};
            use tokio::net::TcpListener;

            let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr = listener.local_addr().unwrap();
            let conns = Arc::new(AtomicUsize::new(0));
            let server_conns = conns.clone();

            let server = tokio::spawn(async move {
                while let Ok((mut sock, _)) = listener.accept().await {
                    server_conns.fetch_add(1, Ordering::Relaxed);
                    tokio::spawn(async move {
                        let mut reader = BufReader::new(&mut sock);
                        loop {
                            let mut req_line = String::new();
                            if reader.read_line(&mut req_line).await.unwrap_or(0) == 0 {
                                break;
                            }
                            let path = req_line
                                .split_whitespace()
                                .nth(1)
                                .unwrap_or("/")
                                .to_string();
                            loop {
                                let mut h = String::new();
                                let n = reader.read_line(&mut h).await.unwrap_or(0);
                                if n == 0 || h == "\r\n" || h == "\n" {
                                    break;
                                }
                            }
                            let out: Vec<u8> = match path.as_str() {
                            "/ok" => b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello".to_vec(),
                            "/chunked-gz" => {
                                use flate2::Compression;
                                use flate2::write::GzEncoder;
                                use std::io::Write as _;

                                let mut enc = GzEncoder::new(Vec::new(), Compression::default());
                                enc.write_all(b"compressed swampbox payload").unwrap();
                                let gz = enc.finish().unwrap();
                                let mut resp = b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Encoding: gzip\r\n\r\n".to_vec();
                                let mid = gz.len() / 2;
                                resp.extend_from_slice(format!("{mid:x}\r\n").as_bytes());
                                resp.extend_from_slice(&gz[..mid]);
                                resp.extend_from_slice(b"\r\n");
                                resp.extend_from_slice(
                                    format!("{:x}\r\n", gz.len() - mid).as_bytes(),
                                );
                                resp.extend_from_slice(&gz[mid..]);
                                resp.extend_from_slice(b"\r\n0\r\n\r\n");
                                resp
                            }
                            "/redir" => {
                                b"HTTP/1.1 302 Found\r\nLocation: /ok\r\nContent-Length: 0\r\n\r\n"
                                    .to_vec()
                            }
                            _ => b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n".to_vec(),
                        };
                            if reader.get_mut().write_all(&out).await.is_err() {
                                break;
                            }
                        }
                    });
                }
            });

            let client = HttpClient::new();
            let base = format!("http://{addr}");

            // 1. Plain Content-Length GET (populates keep-alive pool).
            let r1 = client.get(format!("{base}/ok")).send().await.unwrap();
            assert_eq!(r1.status, 200);
            assert_eq!(r1.text().unwrap(), "hello");

            // 2. Chunked + gzip GET (reuses the same pooled TCP connection!).
            let r2 = client
                .get(format!("{base}/chunked-gz"))
                .send()
                .await
                .unwrap();
            assert_eq!(r2.status, 200);
            assert_eq!(r2.text().unwrap(), "compressed swampbox payload");
            assert_eq!(conns.load(Ordering::Relaxed), 1);

            // 3. Enforce max_bytes on decompressed gzip output.
            let err = client
                .get(format!("{base}/chunked-gz"))
                .max_bytes(8)
                .send()
                .await
                .unwrap_err();
            assert!(err.limit_exceeded);

            // 4. Follow 302 redirect.
            let r3 = client.get(format!("{base}/redir")).send().await.unwrap();
            assert_eq!(r3.status, 200);
            assert_eq!(r3.text().unwrap(), "hello");

            server.abort();
        });
    }

    #[test]
    fn loopback_download_stale_pool_post_continue_timeout_and_cross_host_redirect() {
        crate::test_util::block_on(async {
            use crate::test_util::TempDir;
            use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
            use tokio::net::TcpListener;

            // Server A: handles POST JSON, 100 Continue, stale keep-alive close, download (CL/chunked/EOF),
            // slow timeout, and redirect to Server B (different host string: 127.0.0.1 vs localhost).
            let listener_a = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr_a = listener_a.local_addr().unwrap();
            let listener_b = TcpListener::bind("127.0.0.1:0").await.unwrap();
            let addr_b = listener_b.local_addr().unwrap();

            let b_saw_auth = Arc::new(AtomicBool::new(false));
            let b_saw_cookie = Arc::new(AtomicBool::new(false));
            let b_auth_flag = Arc::clone(&b_saw_auth);
            let b_cookie_flag = Arc::clone(&b_saw_cookie);

            let server_b = tokio::spawn(async move {
                while let Ok((mut sock, _)) = listener_b.accept().await {
                    let auth_f = Arc::clone(&b_auth_flag);
                    let cookie_f = Arc::clone(&b_cookie_flag);
                    tokio::spawn(async move {
                        let mut reader = BufReader::new(&mut sock);
                        let mut line = String::new();
                        if reader.read_line(&mut line).await.unwrap_or(0) == 0 {
                            return;
                        }
                        loop {
                            line.clear();
                            let n = reader.read_line(&mut line).await.unwrap_or(0);
                            if n == 0 || line == "\r\n" || line == "\n" {
                                break;
                            }
                            let lower = line.to_ascii_lowercase();
                            if lower.starts_with("authorization:") {
                                auth_f.store(true, Ordering::Relaxed);
                            }
                            if lower.starts_with("cookie:") {
                                cookie_f.store(true, Ordering::Relaxed);
                            }
                        }
                        let _ = reader
                        .get_mut()
                        .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nland")
                        .await;
                    });
                }
            });

            let stale_hits = Arc::new(AtomicUsize::new(0));
            let stale_hits_srv = Arc::clone(&stale_hits);
            let server_a = tokio::spawn(async move {
                while let Ok((mut sock, _)) = listener_a.accept().await {
                    let hits = Arc::clone(&stale_hits_srv);
                    tokio::spawn(async move {
                        let mut reader = BufReader::new(&mut sock);
                        loop {
                            let mut req_line = String::new();
                            if reader.read_line(&mut req_line).await.unwrap_or(0) == 0 {
                                break;
                            }
                            let mut parts = req_line.split_whitespace();
                            let _method = parts.next().unwrap_or("");
                            let path = parts.next().unwrap_or("/").to_string();
                            let mut content_len = 0usize;
                            loop {
                                let mut h = String::new();
                                let n = reader.read_line(&mut h).await.unwrap_or(0);
                                if n == 0 || h == "\r\n" || h == "\n" {
                                    break;
                                }
                                if let Some((k, v)) = h.split_once(':')
                                    && k.trim().eq_ignore_ascii_case("content-length")
                                {
                                    content_len = v.trim().parse().unwrap_or(0);
                                }
                            }
                            let mut body = vec![0u8; content_len];
                            if content_len > 0 && reader.read_exact(&mut body).await.is_err() {
                                break;
                            }
                            match path.as_str() {
                                "/echo" => {
                                    let resp = format!(
                                        "HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: {}\r\n\r\n",
                                        body.len()
                                    );
                                    let _ = reader.get_mut().write_all(resp.as_bytes()).await;
                                    let _ = reader.get_mut().write_all(&body).await;
                                }
                                "/stale" => {
                                    let n = hits.fetch_add(1, Ordering::Relaxed);
                                    // Claim keep-alive on 1st call, then abruptly close TCP so 2nd call hits stale socket!
                                    let _ = reader
                                        .get_mut()
                                        .write_all(
                                            format!(
                                                "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n{n}"
                                            )
                                            .as_bytes(),
                                        )
                                        .await;
                                    break;
                                }
                                "/dl-cl" => {
                                    let payload = vec![b'A'; 40_000];
                                    let head = format!(
                                        "HTTP/1.1 200 OK\r\nContent-Length: {}\r\n\r\n",
                                        payload.len()
                                    );
                                    let _ = reader.get_mut().write_all(head.as_bytes()).await;
                                    let _ = reader.get_mut().write_all(&payload).await;
                                }
                                "/dl-chunked" => {
                                    let _ = reader
                                    .get_mut()
                                    .write_all(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n")
                                    .await;
                                }
                                "/dl-eof" => {
                                    let _ = reader
                                    .get_mut()
                                    .write_all(b"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nuntil-eof-body")
                                    .await;
                                    break;
                                }
                                "/slow" => {
                                    tokio::time::sleep(Duration::from_millis(500)).await;
                                    let _ = reader
                                        .get_mut()
                                        .write_all(
                                            b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok",
                                        )
                                        .await;
                                }
                                "/cross-redir" => {
                                    let resp = format!(
                                        "HTTP/1.1 302 Found\r\nLocation: http://localhost:{}/landing\r\nContent-Length: 0\r\n\r\n",
                                        addr_b.port()
                                    );
                                    let _ = reader.get_mut().write_all(resp.as_bytes()).await;
                                }
                                _ => {
                                    let _ = reader
                                        .get_mut()
                                        .write_all(
                                            b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n",
                                        )
                                        .await;
                                }
                            }
                        }
                    });
                }
            });

            let client = HttpClient::new();
            let base = format!("http://{addr_a}");

            // 1. POST JSON + 100 Continue interim status handling
            let r = client
                .post(format!("{base}/echo"))
                .header("Content-Type", "application/json")
                .json(&serde_json::json!({"ok": true, "n": 42}))
                .unwrap()
                .send()
                .await
                .unwrap();
            assert_eq!(r.status, 200);
            let parsed: serde_json::Value = r.json().unwrap();
            assert_eq!(parsed["n"], 42);

            // 2. Stale keep-alive retry (server closes connection after claiming keep-alive)
            let r1 = client.get(format!("{base}/stale")).send().await.unwrap();
            assert_eq!(r1.text().unwrap(), "0");
            tokio::time::sleep(Duration::from_millis(20)).await;
            let r2 = client.get(format!("{base}/stale")).send().await.unwrap();
            assert_eq!(r2.text().unwrap(), "1");

            // 3. download_to_file: Content-Length, Chunked, UntilEof, max_bytes, and cancel
            let tmp = TempDir::new();
            let p_cl = tmp.path().join("cl.bin");
            let out_cl = client
                .get(format!("{base}/dl-cl"))
                .download_to_file(p_cl.clone(), 100_000, || false)
                .await
                .unwrap();
            assert_eq!(out_cl.status, 200);
            assert_eq!(out_cl.written, 40_000);
            assert_eq!(std::fs::read(&p_cl).unwrap().len(), 40_000);

            // Exceeds max_bytes
            let err_lim = client
                .get(format!("{base}/dl-cl"))
                .download_to_file(tmp.path().join("too_big.bin"), 1024, || false)
                .await
                .unwrap_err();
            assert!(err_lim.limit_exceeded);

            // Cancelled before start
            let err_cancel = client
                .get(format!("{base}/dl-cl"))
                .download_to_file(tmp.path().join("cancel.bin"), 100_000, || true)
                .await
                .unwrap_err();
            assert!(err_cancel.cancelled);

            // Chunked download
            let path_chunked = tmp.path().join("ch.bin");
            let res_chunked = client
                .get(format!("{base}/dl-chunked"))
                .download_to_file(path_chunked.clone(), 1024, || false)
                .await
                .unwrap();
            assert_eq!(res_chunked.written, 11);
            assert_eq!(std::fs::read(&path_chunked).unwrap(), b"hello world");

            // UntilEof download
            let p_eof = tmp.path().join("eof.bin");
            let out_eof = client
                .get(format!("{base}/dl-eof"))
                .download_to_file(p_eof.clone(), 1024, || false)
                .await
                .unwrap();
            assert_eq!(out_eof.written, 14);
            assert_eq!(std::fs::read(&p_eof).unwrap(), b"until-eof-body");

            // 4. Timeout
            let err_to = client
                .get(format!("{base}/slow"))
                .timeout(Duration::from_millis(80))
                .send()
                .await
                .unwrap_err();
            assert!(err_to.is_timeout());

            // 5. Cross-host redirect MUST strip Cookie & Authorization
            let r_cross = client
                .get(format!("{base}/cross-redir"))
                .header("Cookie", "SID=secret")
                .header("Authorization", "SAPISIDHASH secret")
                .send()
                .await
                .unwrap();
            assert_eq!(r_cross.status, 200);
            assert_eq!(r_cross.text().unwrap(), "land");
            assert!(!b_saw_auth.load(Ordering::Relaxed));
            assert!(!b_saw_cookie.load(Ordering::Relaxed));

            server_a.abort();
            server_b.abort();
        });
    }
}
