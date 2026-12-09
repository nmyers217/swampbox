use std::io::{self, Read, Seek, SeekFrom};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use log::warn;
use reqwest::header::{CONTENT_LENGTH, CONTENT_RANGE, RANGE, USER_AGENT};
use swampbox_core::error::{ErrorCode, SwampboxError};
use symphonia::core::io::MediaSource;
use tokio::runtime::Handle as TokioHandle;
use tokio::sync::Notify;

/// HTTP range chunk size (256 KB keeps memory flat and streams smoothly from googlevideo).
const HTTP_CHUNK_BYTES: u64 = 256 * 1024;

#[derive(Debug, Clone)]
pub(crate) struct CancelToken(Arc<(AtomicBool, Notify)>);

impl CancelToken {
    pub(crate) fn new() -> Self {
        Self(Arc::new((AtomicBool::new(false), Notify::new())))
    }

    pub(crate) fn cancel(&self) {
        self.0.0.store(true, Ordering::Release);
        self.0.1.notify_waiters();
    }

    pub(crate) fn is_cancelled(&self) -> bool {
        self.0.0.load(Ordering::Acquire)
    }

    async fn cancelled(&self) {
        loop {
            let notified = self.0.1.notified();
            tokio::pin!(notified);
            notified.as_mut().enable();
            if self.is_cancelled() {
                return;
            }
            notified.await;
        }
    }
}

#[derive(Debug)]
pub(crate) enum TrackErr {
    Expired(String),
    Failed(SwampboxError),
}

impl TrackErr {
    pub(crate) fn failed(msg: impl Into<String>) -> Self {
        Self::Failed(SwampboxError::new(ErrorCode::AudioFailed, msg))
    }

    pub(crate) fn from_io(ctx: &str, err: &io::Error) -> Self {
        if err.kind() == io::ErrorKind::PermissionDenied {
            Self::Expired(format!("{ctx}: {err}"))
        } else {
            Self::failed(format!("{ctx}: {err}"))
        }
    }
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

pub(crate) struct HttpRangeSource {
    client: reqwest::Client,
    rt: TokioHandle,
    url: String,
    user_agent: String,
    cancel: CancelToken,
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
        cancel: CancelToken,
    ) -> std::result::Result<Self, TrackErr> {
        let mut src = Self {
            client,
            rt,
            url,
            user_agent,
            cancel,
            pos: 0,
            total_len: None,
            buf: Vec::new(),
            buf_start: 0,
        };
        src.fetch_chunk(0)
            .map_err(|e| TrackErr::from_io("stream open failed", &e))?;
        Ok(src)
    }

    fn fetch_chunk(&mut self, offset: u64) -> io::Result<()> {
        if self.cancel.is_cancelled() {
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
            if self.cancel.is_cancelled() {
                return Err(cancelled_io_err());
            }

            let cancel = &self.cancel;
            let res = self.rt.block_on(async {
                let fetch_fut = async {
                    let resp = self
                        .client
                        .get(&self.url)
                        .timeout(Duration::from_secs(20))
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
                        (status == reqwest::StatusCode::OK)
                            .then(|| {
                                resp.headers()
                                    .get(CONTENT_LENGTH)
                                    .and_then(|v| v.to_str().ok())
                                    .and_then(|s| s.parse::<u64>().ok())
                            })
                            .flatten()
                    });

                    let bytes = resp
                        .bytes()
                        .await
                        .map_err(|e| io::Error::other(e.to_string()))?;
                    Ok((bytes.to_vec(), total))
                };

                tokio::select! {
                    biased;
                    () = cancel.cancelled() => Err(cancelled_io_err()),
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
                Err(e) if e.kind() == io::ErrorKind::ConnectionAborted => return Err(e),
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
                                () = cancel.cancelled() => true,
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
    hdr?.rsplit_once('/')?.1.trim().parse::<u64>().ok()
}

impl Read for HttpRangeSource {
    fn read(&mut self, out: &mut [u8]) -> io::Result<usize> {
        if out.is_empty() {
            return Ok(0);
        }
        if self.cancel.is_cancelled() {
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
            SeekFrom::Current(d) => self.pos.saturating_add_signed(d),
            SeekFrom::End(d) => {
                let total = self.total_len.ok_or_else(|| {
                    io::Error::new(io::ErrorKind::Unsupported, "unknown stream length")
                })?;
                total.saturating_add_signed(d)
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
        let cancel = CancelToken::new();
        cancel.cancel();
        let src = HttpRangeSource {
            client: reqwest::Client::new(),
            rt: rt.handle().clone(),
            url: "http://127.0.0.1:1/unused".to_string(),
            user_agent: "test".to_string(),
            cancel,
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
