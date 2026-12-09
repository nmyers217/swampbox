#![allow(unsafe_code)]

use std::collections::VecDeque;
use std::ffi::{CStr, CString, c_char, c_int, c_long, c_void};
use std::fmt;
use std::fs::File;
use std::io::Write;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use log::{debug, warn};
use percent_encoding::{AsciiSet, NON_ALPHANUMERIC, percent_decode_str, utf8_percent_encode};
use serde::Serialize;
use serde::de::DeserializeOwned;
use tokio::sync::oneshot;

use crate::trim_heap;

/// Exit the shared `curl_multi` worker thread after this much idle time so a paused daemon
/// releases its OS thread and libcurl connection/TLS caches.
const CURL_WORKER_IDLE_EXIT: Duration = Duration::from_secs(60);

/// Characters left unencoded in query values (RFC 3986 unreserved: A-Z a-z 0-9 - . _ ~).
const QUERY_ENCODE_SET: &AsciiSet = &NON_ALPHANUMERIC
    .remove(b'-')
    .remove(b'.')
    .remove(b'_')
    .remove(b'~');

#[repr(C)]
struct SbCurlMulti {
    _private: [u8; 0],
}

#[repr(C)]
struct SbCurlReq {
    _private: [u8; 0],
}

type WriteCb = unsafe extern "C" fn(*const u8, usize, *mut c_void) -> usize;
type HeaderCb = unsafe extern "C" fn(*const u8, usize, *mut c_void) -> usize;
type CancelCb = unsafe extern "C" fn(*mut c_void) -> c_int;

unsafe extern "C" {
    fn sb_curl_multi_new() -> *mut SbCurlMulti;
    fn sb_curl_multi_free(m: *mut SbCurlMulti);
    fn sb_curl_multi_wakeup(m: *mut SbCurlMulti);
    fn sb_curl_multi_add(
        m: *mut SbCurlMulti,
        url: *const c_char,
        is_post: c_int,
        headers: *const *const c_char,
        header_count: usize,
        body: *const u8,
        body_len: usize,
        timeout_ms: c_long,
        write_cb: WriteCb,
        header_cb: HeaderCb,
        cancel_cb: CancelCb,
        userdata: *mut c_void,
    ) -> *mut SbCurlReq;
    fn sb_curl_multi_perform(m: *mut SbCurlMulti) -> c_int;
    fn sb_curl_multi_poll(m: *mut SbCurlMulti, timeout_ms: c_int) -> c_int;
    fn sb_curl_multi_pop_done(
        m: *mut SbCurlMulti,
        out_userdata: *mut *mut c_void,
        out_http_status: *mut c_long,
        out_curl_code: *mut c_int,
        out_is_timeout: *mut c_int,
        err_buf: *mut c_char,
        err_buf_len: usize,
    ) -> c_int;
}

#[derive(Clone, Copy)]
struct MultiPtr(*mut SbCurlMulti);

// SAFETY: `SbCurlMulti` is driven exclusively by the single HTTP worker thread; only
// `sb_curl_multi_wakeup` (documented thread-safe by libcurl) is called from other threads
// while holding `HttpInner::worker` so the pointer is guaranteed live.
unsafe impl Send for MultiPtr {}

#[derive(Debug, Clone)]
pub struct HttpError {
    pub message: String,
    pub timeout: bool,
    pub cancelled: bool,
    pub limit_exceeded: bool,
}

impl HttpError {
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

enum BodySink {
    Memory {
        buf: Vec<u8>,
        max_bytes: Option<usize>,
    },
    File {
        path: PathBuf,
        file: Option<File>,
        written: u64,
        max_bytes: u64,
        io_err: Option<String>,
    },
}

struct TransferCtx {
    sink: BodySink,
    headers: Vec<(String, String)>,
    last_status: u16,
    cancel_fn: Option<Box<dyn Fn() -> bool + Send>>,
    aborted_limit: bool,
    aborted_cancel: bool,
    aborted_non_2xx: bool,
    done_tx: Option<oneshot::Sender<std::result::Result<CompletedTransfer, HttpError>>>,
}

enum CompletedTransfer {
    Memory(HttpResponse),
    File(DownloadOutcome),
}

struct HttpJob {
    url: String,
    is_post: bool,
    headers: Vec<(String, String)>,
    body: Vec<u8>,
    timeout_ms: c_long,
    ctx: Box<TransferCtx>,
}

struct WorkerSlot {
    multi: MultiPtr,
    queue: VecDeque<HttpJob>,
}

struct HttpInner {
    worker: Mutex<Option<WorkerSlot>>,
}

impl fmt::Debug for HttpInner {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("HttpInner").finish_non_exhaustive()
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
                worker: Mutex::new(None),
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

    pub fn wakeup(&self) {
        if let Ok(guard) = self.inner.worker.lock()
            && let Some(slot) = guard.as_ref()
        {
            unsafe { sb_curl_multi_wakeup(slot.multi.0) };
        }
    }

    fn enqueue(&self, job: HttpJob) -> std::result::Result<(), HttpError> {
        let mut guard = self
            .inner
            .worker
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if let Some(slot) = guard.as_mut() {
            let multi = slot.multi;
            slot.queue.push_back(job);
            unsafe { sb_curl_multi_wakeup(multi.0) };
            return Ok(());
        }

        let raw = unsafe { sb_curl_multi_new() };
        if raw.is_null() {
            return Err(HttpError {
                message: "curl_multi_init failed".to_string(),
                timeout: false,
                cancelled: false,
                limit_exceeded: false,
            });
        }
        let multi = MultiPtr(raw);
        let mut queue = VecDeque::with_capacity(4);
        queue.push_back(job);
        *guard = Some(WorkerSlot { multi, queue });

        let inner = Arc::clone(&self.inner);
        if let Err(e) = thread::Builder::new()
            .name("swampbox-http".to_string())
            .spawn(move || run_worker(&inner, multi))
        {
            *guard = None;
            unsafe { sb_curl_multi_free(raw) };
            return Err(HttpError {
                message: format!("spawn http worker: {e}"),
                timeout: false,
                cancelled: false,
                limit_exceeded: false,
            });
        }
        Ok(())
    }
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

    pub fn json<T: Serialize>(mut self, val: &T) -> std::result::Result<Self, HttpError> {
        self.body = serde_json::to_vec(val).map_err(|e| HttpError {
            message: format!("serialize json: {e}"),
            timeout: false,
            cancelled: false,
            limit_exceeded: false,
        })?;
        Ok(self)
    }

    #[must_use]
    pub fn max_bytes(mut self, limit: usize) -> Self {
        self.max_bytes = Some(limit);
        self
    }

    pub async fn send(self) -> std::result::Result<HttpResponse, HttpError> {
        self.send_inner(None).await
    }

    pub async fn send_cancellable<F>(
        self,
        cancel_fn: F,
    ) -> std::result::Result<HttpResponse, HttpError>
    where
        F: Fn() -> bool + Send + 'static,
    {
        self.send_inner(Some(Box::new(cancel_fn))).await
    }

    async fn send_inner(
        self,
        cancel_fn: Option<Box<dyn Fn() -> bool + Send>>,
    ) -> std::result::Result<HttpResponse, HttpError> {
        let (tx, rx) = oneshot::channel();
        let job = HttpJob {
            url: self.url,
            is_post: self.is_post,
            headers: self.headers,
            body: self.body,
            timeout_ms: self.timeout.as_millis().min(c_long::MAX as u128) as c_long,
            ctx: Box::new(TransferCtx {
                sink: BodySink::Memory {
                    buf: Vec::new(),
                    max_bytes: self.max_bytes,
                },
                headers: Vec::new(),
                last_status: 0,
                cancel_fn,
                aborted_limit: false,
                aborted_cancel: false,
                aborted_non_2xx: false,
                done_tx: Some(tx),
            }),
        };
        self.client.enqueue(job)?;
        match rx.await {
            Ok(Ok(CompletedTransfer::Memory(resp))) => Ok(resp),
            Ok(Ok(CompletedTransfer::File(_))) => unreachable!(),
            Ok(Err(e)) => Err(e),
            Err(_) => Err(HttpError {
                message: "http worker dropped".to_string(),
                timeout: false,
                cancelled: false,
                limit_exceeded: false,
            }),
        }
    }

    pub async fn download_to_file<F>(
        self,
        path: PathBuf,
        max_bytes: u64,
        cancel_fn: F,
    ) -> std::result::Result<DownloadOutcome, HttpError>
    where
        F: Fn() -> bool + Send + 'static,
    {
        let (tx, rx) = oneshot::channel();
        let job = HttpJob {
            url: self.url,
            is_post: false,
            headers: self.headers,
            body: Vec::new(),
            timeout_ms: self.timeout.as_millis().min(c_long::MAX as u128) as c_long,
            ctx: Box::new(TransferCtx {
                sink: BodySink::File {
                    path,
                    file: None,
                    written: 0,
                    max_bytes,
                    io_err: None,
                },
                headers: Vec::new(),
                last_status: 0,
                cancel_fn: Some(Box::new(cancel_fn)),
                aborted_limit: false,
                aborted_cancel: false,
                aborted_non_2xx: false,
                done_tx: Some(tx),
            }),
        };
        self.client.enqueue(job)?;
        match rx.await {
            Ok(Ok(CompletedTransfer::File(out))) => Ok(out),
            Ok(Ok(CompletedTransfer::Memory(_))) => unreachable!(),
            Ok(Err(e)) => Err(e),
            Err(_) => Err(HttpError {
                message: "http worker dropped".to_string(),
                timeout: false,
                cancelled: false,
                limit_exceeded: false,
            }),
        }
    }
}

unsafe extern "C" fn on_header(data: *const u8, len: usize, ud: *mut c_void) -> usize {
    let ctx = unsafe { &mut *ud.cast::<TransferCtx>() };
    let bytes = unsafe { std::slice::from_raw_parts(data, len) };
    let line = std::str::from_utf8(bytes)
        .unwrap_or("")
        .trim_end_matches(['\r', '\n']);

    if line.starts_with("HTTP/") {
        // New status block (initial response or post-redirect response): clear previous headers.
        ctx.headers.clear();
        ctx.last_status = line
            .split_whitespace()
            .nth(1)
            .and_then(|s| s.parse::<u16>().ok())
            .unwrap_or(0);
        return len;
    }

    if let Some((name, val)) = line.split_once(':') {
        let key = name.trim().to_ascii_lowercase();
        let value = val.trim().to_string();
        if key == "content-length"
            && let Ok(cl) = value.parse::<u64>()
        {
            match &ctx.sink {
                BodySink::Memory {
                    max_bytes: Some(lim),
                    ..
                } if cl > *lim as u64 => {
                    ctx.aborted_limit = true;
                    return 0;
                }
                BodySink::File { max_bytes, .. } if *max_bytes > 0 && cl > *max_bytes => {
                    ctx.aborted_limit = true;
                    return 0;
                }
                _ => {}
            }
        }
        ctx.headers.push((key, value));
    }
    len
}

unsafe extern "C" fn on_write(data: *const u8, len: usize, ud: *mut c_void) -> usize {
    let ctx = unsafe { &mut *ud.cast::<TransferCtx>() };
    if ctx.cancel_fn.as_ref().is_some_and(|f| f()) {
        ctx.aborted_cancel = true;
        return 0;
    }
    let bytes = unsafe { std::slice::from_raw_parts(data, len) };
    match &mut ctx.sink {
        BodySink::Memory { buf, max_bytes } => {
            if let Some(lim) = *max_bytes
                && buf.len().saturating_add(len) > lim
            {
                ctx.aborted_limit = true;
                return 0;
            }
            buf.extend_from_slice(bytes);
            len
        }
        BodySink::File {
            path,
            file,
            written,
            max_bytes,
            io_err,
        } => {
            if !(200..300).contains(&ctx.last_status) {
                ctx.aborted_non_2xx = true;
                return 0;
            }
            if *max_bytes > 0 && written.saturating_add(len as u64) > *max_bytes {
                ctx.aborted_limit = true;
                return 0;
            }
            if file.is_none() {
                match File::create(&*path) {
                    Ok(f) => *file = Some(f),
                    Err(e) => {
                        *io_err = Some(format!("create part file: {e}"));
                        return 0;
                    }
                }
            }
            if let Some(f) = file.as_mut() {
                if let Err(e) = f.write_all(bytes) {
                    *io_err = Some(format!("write part file: {e}"));
                    return 0;
                }
                *written = written.saturating_add(len as u64);
            }
            len
        }
    }
}

unsafe extern "C" fn on_cancel(ud: *mut c_void) -> c_int {
    let ctx = unsafe { &mut *ud.cast::<TransferCtx>() };
    if ctx.cancel_fn.as_ref().is_some_and(|f| f()) {
        ctx.aborted_cancel = true;
        return 1;
    }
    0
}

fn finish_transfer(
    mut ctx: TransferCtx,
    http_status: c_long,
    curl_code: c_int,
    is_timeout: bool,
    err_msg: String,
) {
    let Some(tx) = ctx.done_tx.take() else {
        return;
    };
    let status = u16::try_from(http_status).unwrap_or(ctx.last_status);
    let content_length = ctx
        .headers
        .iter()
        .rev()
        .find(|(k, _)| k == "content-length")
        .and_then(|(_, v)| v.trim().parse::<u64>().ok());

    if ctx.aborted_non_2xx {
        let _ = tx.send(Ok(CompletedTransfer::File(DownloadOutcome {
            status,
            content_length,
            written: 0,
        })));
        return;
    }
    if ctx.aborted_cancel {
        let _ = tx.send(Err(HttpError {
            message: "cancelled".to_string(),
            timeout: false,
            cancelled: true,
            limit_exceeded: false,
        }));
        return;
    }
    if ctx.aborted_limit {
        let _ = tx.send(Err(HttpError {
            message: "response exceeds size limit".to_string(),
            timeout: false,
            cancelled: false,
            limit_exceeded: true,
        }));
        return;
    }
    if let BodySink::File {
        io_err: Some(e), ..
    } = &ctx.sink
    {
        let _ = tx.send(Err(HttpError {
            message: e.clone(),
            timeout: false,
            cancelled: false,
            limit_exceeded: false,
        }));
        return;
    }
    if curl_code != 0 {
        let _ = tx.send(Err(HttpError {
            message: err_msg,
            timeout: is_timeout,
            cancelled: false,
            limit_exceeded: false,
        }));
        return;
    }

    match ctx.sink {
        BodySink::Memory { buf, .. } => {
            let _ = tx.send(Ok(CompletedTransfer::Memory(HttpResponse {
                status,
                headers: ctx.headers,
                body: buf,
            })));
        }
        BodySink::File {
            mut file, written, ..
        } => {
            if let Some(f) = file.as_mut()
                && let Err(e) = f.flush()
            {
                let _ = tx.send(Err(HttpError {
                    message: format!("flush part file: {e}"),
                    timeout: false,
                    cancelled: false,
                    limit_exceeded: false,
                }));
                return;
            }
            drop(file);
            let _ = tx.send(Ok(CompletedTransfer::File(DownloadOutcome {
                status,
                content_length,
                written,
            })));
        }
    }
}

fn add_job_to_multi(multi: *mut SbCurlMulti, job: HttpJob) {
    let Ok(url_c) = CString::new(job.url.as_str()) else {
        if let Some(tx) = job.ctx.done_tx {
            let _ = tx.send(Err(HttpError {
                message: "invalid url (interior NUL)".to_string(),
                timeout: false,
                cancelled: false,
                limit_exceeded: false,
            }));
        }
        return;
    };

    let hdr_cstrings: Vec<CString> = job
        .headers
        .iter()
        .filter_map(|(k, v)| CString::new(format!("{k}: {v}")).ok())
        .collect();
    let hdr_ptrs: Vec<*const c_char> = hdr_cstrings.iter().map(|s| s.as_ptr()).collect();

    let raw_ctx = Box::into_raw(job.ctx);
    let handle = unsafe {
        sb_curl_multi_add(
            multi,
            url_c.as_ptr(),
            c_int::from(job.is_post),
            hdr_ptrs.as_ptr(),
            hdr_ptrs.len(),
            job.body.as_ptr(),
            job.body.len(),
            job.timeout_ms,
            on_write,
            on_header,
            on_cancel,
            raw_ctx.cast::<c_void>(),
        )
    };
    if handle.is_null() {
        let mut ctx = unsafe { Box::from_raw(raw_ctx) };
        if let Some(tx) = ctx.done_tx.take() {
            let _ = tx.send(Err(HttpError {
                message: "curl_easy_init failed".to_string(),
                timeout: false,
                cancelled: false,
                limit_exceeded: false,
            }));
        }
    }
}

fn run_worker(inner: &HttpInner, multi: MultiPtr) {
    debug!("libcurl HTTP worker thread started");
    let mut idle_since: Option<Instant> = None;
    let mut err_buf = [0 as c_char; 256];

    loop {
        let incoming: Vec<HttpJob> = {
            let mut guard = inner
                .worker
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            guard
                .as_mut()
                .map_or_default(|slot| slot.queue.drain(..).collect())
        };
        for job in incoming {
            add_job_to_multi(multi.0, job);
            idle_since = None;
        }

        let running = unsafe { sb_curl_multi_perform(multi.0) };
        if running < 0 {
            warn!("curl_multi_perform failed");
        }

        loop {
            let mut ud: *mut c_void = std::ptr::null_mut();
            let mut status: c_long = 0;
            let mut curl_code: c_int = 0;
            let mut is_timeout: c_int = 0;
            let got = unsafe {
                sb_curl_multi_pop_done(
                    multi.0,
                    &raw mut ud,
                    &raw mut status,
                    &raw mut curl_code,
                    &raw mut is_timeout,
                    err_buf.as_mut_ptr(),
                    err_buf.len(),
                )
            };
            if got == 0 {
                break;
            }
            if !ud.is_null() {
                let ctx = unsafe { *Box::from_raw(ud.cast::<TransferCtx>()) };
                let err_msg = unsafe { CStr::from_ptr(err_buf.as_ptr()) }
                    .to_string_lossy()
                    .into_owned();
                finish_transfer(ctx, status, curl_code, is_timeout != 0, err_msg);
            }
        }

        if running > 0 {
            idle_since = None;
            let _ = unsafe { sb_curl_multi_poll(multi.0, 100) };
            continue;
        }

        let since = *idle_since.get_or_insert_with(Instant::now);
        if since.elapsed() >= CURL_WORKER_IDLE_EXIT {
            let mut guard = inner
                .worker
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            if guard.as_ref().is_none_or(|slot| slot.queue.is_empty()) {
                *guard = None;
                drop(guard);
                unsafe { sb_curl_multi_free(multi.0) };
                trim_heap();
                debug!("libcurl HTTP worker exited after idle timeout");
                return;
            }
            continue;
        }

        let _ = unsafe { sb_curl_multi_poll(multi.0, 500) };
    }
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

fn decode_form_component(s: &str) -> String {
    if s.contains('+') {
        let replaced = s.replace('+', " ");
        percent_decode_str(&replaced)
            .decode_utf8_lossy()
            .into_owned()
    } else {
        percent_decode_str(s).decode_utf8_lossy().into_owned()
    }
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
    let enc_key = utf8_percent_encode(key, QUERY_ENCODE_SET).to_string();
    let enc_val = utf8_percent_encode(val, QUERY_ENCODE_SET).to_string();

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
}
