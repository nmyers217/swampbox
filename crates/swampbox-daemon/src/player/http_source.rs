use std::io::{self, Read, Seek, SeekFrom};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use reqwest::header::{CONTENT_LENGTH, CONTENT_RANGE, RANGE, USER_AGENT};
use swampbox_core::error::{ErrorCode, SwampboxError};
use symphonia::core::io::MediaSource;
use tokio::runtime::Handle as TokioHandle;
use tokio::sync::Notify;
use tracing::warn;

/// HTTP range chunk size (256 KB keeps memory flat and streams smoothly from googlevideo).
const HTTP_CHUNK_BYTES: u64 = 256 * 1024;

#[derive(Debug, Clone)]
pub(crate) struct CancelToken {
    pub(crate) flag: Arc<AtomicBool>,
    pub(crate) notify: Arc<Notify>,
}

impl CancelToken {
    pub(crate) fn new() -> Self {
        Self {
            flag: Arc::new(AtomicBool::new(false)),
            notify: Arc::new(Notify::new()),
        }
    }

    pub(crate) fn cancel(&self) {
        self.flag.store(true, Ordering::Release);
        self.notify.notify_waiters();
    }

    pub(crate) fn is_cancelled(&self) -> bool {
        self.flag.load(Ordering::Acquire)
    }
}

#[derive(Debug)]
pub(crate) enum TrackErr {
    Expired(String),
    Failed(SwampboxError),
}

fn cancelled_io_err() -> io::Error {
    // IMPORTANT: Never use `ErrorKind::Interrupted` here — Symphonia's
    // `MediaSourceStream` treats `Interrupted` as EINTR and retries `read()`
    // in a tight infinite loop, wedging the audio thread at 100% CPU.
    io::Error::new(io::ErrorKind::ConnectionAborted, "cancelled")
}

fn is_expired_status(status: reqwest::StatusCode) -> bool {
    status == reqwest::StatusCode::FORBIDDEN || status == reqwest::StatusCode::GONE
}

async fn wait_cancelled(cancel: &AtomicBool, notify: &Notify) {
    loop {
        let notified = notify.notified();
        tokio::pin!(notified);
        notified.as_mut().enable();
        if cancel.load(Ordering::Acquire) {
            return;
        }
        notified.await;
    }
}

pub(crate) struct HttpRangeSource {
    client: reqwest::Client,
    rt: TokioHandle,
    url: String,
    user_agent: String,
    cancel: Arc<AtomicBool>,
    cancel_notify: Arc<Notify>,
    pos: u64,
    total_len: Option<u64>,
    buf: Vec<u8>,
    buf_start: u64,
}

impl HttpRangeSource {
    pub(crate) fn open(
        client: reqwest::Client,
        rt: TokioHandle,
        url: String,
        user_agent: String,
        cancel: Arc<AtomicBool>,
        cancel_notify: Arc<Notify>,
    ) -> std::result::Result<Self, TrackErr> {
        let mut src = Self {
            client,
            rt,
            url,
            user_agent,
            cancel,
            cancel_notify,
            pos: 0,
            total_len: None,
            buf: Vec::new(),
            buf_start: 0,
        };
        src.fetch_chunk(0).map_err(|e| {
            if e.kind() == io::ErrorKind::PermissionDenied {
                TrackErr::Expired(format!("stream open failed: {e}"))
            } else {
                TrackErr::Failed(SwampboxError::new(
                    ErrorCode::AudioFailed,
                    format!("stream open failed: {e}"),
                ))
            }
        })?;
        Ok(src)
    }

    fn fetch_chunk(&mut self, offset: u64) -> io::Result<()> {
        if self.cancel.load(Ordering::Acquire) {
            return Err(cancelled_io_err());
        }
        if let Some(total) = self.total_len
            && offset >= total
        {
            self.buf.clear();
            self.buf_start = offset;
            return Ok(());
        }

        let end = match self.total_len {
            Some(total) => (offset + HTTP_CHUNK_BYTES - 1).min(total.saturating_sub(1)),
            None => offset + HTTP_CHUNK_BYTES - 1,
        };
        let range_hdr = format!("bytes={offset}-{end}");

        let mut last_err: Option<io::Error> = None;
        for attempt in 0..3u8 {
            if self.cancel.load(Ordering::Acquire) {
                return Err(cancelled_io_err());
            }

            let cancel = &self.cancel;
            let cancel_notify = &self.cancel_notify;
            let res = self.rt.block_on(async {
                let fetch_fut = async {
                    let resp = self
                        .client
                        .get(&self.url)
                        .timeout(std::time::Duration::from_secs(20))
                        .header(USER_AGENT, &self.user_agent)
                        .header(RANGE, &range_hdr)
                        .send()
                        .await
                        .map_err(|e| io::Error::other(e.to_string()))?;

                    let status = resp.status();
                    if status == reqwest::StatusCode::RANGE_NOT_SATISFIABLE {
                        return Ok((Vec::new(), self.total_len));
                    }
                    if is_expired_status(status) {
                        return Err(io::Error::new(
                            io::ErrorKind::PermissionDenied,
                            format!("HTTP {status}"),
                        ));
                    }
                    if !status.is_success() {
                        return Err(io::Error::other(format!("HTTP {status}")));
                    }

                    let total = parse_content_range_total(
                        resp.headers()
                            .get(CONTENT_RANGE)
                            .and_then(|v| v.to_str().ok()),
                    )
                    .or_else(|| {
                        if status == reqwest::StatusCode::OK {
                            resp.headers()
                                .get(CONTENT_LENGTH)
                                .and_then(|v| v.to_str().ok())
                                .and_then(|s| s.parse::<u64>().ok())
                        } else {
                            None
                        }
                    });

                    let bytes = resp
                        .bytes()
                        .await
                        .map_err(|e| io::Error::other(e.to_string()))?;
                    Ok((bytes.to_vec(), total))
                };

                tokio::select! {
                    biased;
                    () = wait_cancelled(cancel, cancel_notify) => Err(cancelled_io_err()),
                    out = fetch_fut => out,
                }
            });

            match res {
                Ok((bytes, total)) => {
                    if let Some(t) = total {
                        self.total_len = Some(t);
                    }
                    self.buf = bytes;
                    self.buf_start = offset;
                    return Ok(());
                }
                Err(e) if e.kind() == io::ErrorKind::ConnectionAborted => {
                    return Err(e);
                }
                Err(e) if e.kind() == io::ErrorKind::PermissionDenied => {
                    warn!("HTTP range fetch rejected (expired stream URL): {e}");
                    return Err(e);
                }
                Err(e) => {
                    warn!("HTTP range fetch attempt {} failed: {e}", attempt + 1);
                    last_err = Some(e);
                    if attempt < 2 {
                        let backoff = Duration::from_millis(120 * u64::from(attempt + 1));
                        let aborted = self.rt.block_on(async {
                            tokio::select! {
                                biased;
                                () = wait_cancelled(cancel, cancel_notify) => true,
                                () = tokio::time::sleep(backoff) => false,
                            }
                        });
                        if aborted {
                            return Err(cancelled_io_err());
                        }
                    }
                }
            }
        }

        Err(last_err.unwrap_or_else(|| io::Error::other("HTTP range fetch failed")))
    }
}

fn parse_content_range_total(hdr: Option<&str>) -> Option<u64> {
    let s = hdr?;
    let (_, total) = s.rsplit_once('/')?;
    total.trim().parse::<u64>().ok()
}

impl Read for HttpRangeSource {
    fn read(&mut self, out: &mut [u8]) -> io::Result<usize> {
        if out.is_empty() {
            return Ok(0);
        }
        if self.cancel.load(Ordering::Acquire) {
            return Err(cancelled_io_err());
        }

        let buf_end = self.buf_start + self.buf.len() as u64;
        if self.pos < self.buf_start || self.pos >= buf_end {
            self.fetch_chunk(self.pos)?;
        }

        if self.buf.is_empty() {
            return Ok(0);
        }

        let rel = (self.pos - self.buf_start) as usize;
        let avail = self.buf.len().saturating_sub(rel);
        let n = out.len().min(avail);
        out[..n].copy_from_slice(&self.buf[rel..rel + n]);
        self.pos += n as u64;
        Ok(n)
    }
}

impl Seek for HttpRangeSource {
    fn seek(&mut self, style: SeekFrom) -> io::Result<u64> {
        let next = match style {
            SeekFrom::Start(p) => p,
            SeekFrom::Current(d) => {
                if d >= 0 {
                    self.pos.saturating_add(d as u64)
                } else {
                    self.pos.saturating_sub(d.unsigned_abs())
                }
            }
            SeekFrom::End(d) => {
                let total = self.total_len.ok_or_else(|| {
                    io::Error::new(io::ErrorKind::Unsupported, "unknown stream length")
                })?;
                if d >= 0 {
                    total.saturating_add(d as u64)
                } else {
                    total.saturating_sub(d.unsigned_abs())
                }
            }
        };
        self.pos = next;
        Ok(next)
    }
}

impl MediaSource for HttpRangeSource {
    fn is_seekable(&self) -> bool {
        self.total_len.is_some()
    }

    fn byte_len(&self) -> Option<u64> {
        self.total_len
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use symphonia::core::io::{MediaSourceStream, MediaSourceStreamOptions};

    #[test]
    fn parses_content_range_total() {
        assert_eq!(
            parse_content_range_total(Some("bytes 0-262143/5432100")),
            Some(5_432_100)
        );
        assert_eq!(parse_content_range_total(Some("bytes 0-100/*")), None);
        assert_eq!(parse_content_range_total(None), None);
    }

    #[test]
    fn cancelled_io_err_is_not_interrupted() {
        let err = cancelled_io_err();
        assert_ne!(err.kind(), io::ErrorKind::Interrupted);
        assert_eq!(err.kind(), io::ErrorKind::ConnectionAborted);
    }

    #[test]
    fn expired_http_status_matches_403_and_410() {
        assert!(is_expired_status(reqwest::StatusCode::FORBIDDEN));
        assert!(is_expired_status(reqwest::StatusCode::GONE));
        assert!(!is_expired_status(reqwest::StatusCode::OK));
        assert!(!is_expired_status(
            reqwest::StatusCode::INTERNAL_SERVER_ERROR
        ));
    }

    #[test]
    fn cancelled_media_source_stream_exits_without_spinning() {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let cancel = Arc::new(AtomicBool::new(true));
        let src = HttpRangeSource {
            client: reqwest::Client::new(),
            rt: rt.handle().clone(),
            url: "http://127.0.0.1:1/unused".to_string(),
            user_agent: "test".to_string(),
            cancel,
            cancel_notify: Arc::new(Notify::new()),
            pos: 0,
            total_len: Some(1024),
            buf: Vec::new(),
            buf_start: 0,
        };
        let mut mss = MediaSourceStream::new(Box::new(src), MediaSourceStreamOptions::default());
        let err = symphonia::core::io::ReadBytes::read_byte(&mut mss).unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::ConnectionAborted);
    }
}
