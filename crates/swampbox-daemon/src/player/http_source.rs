use std::io::{self, Read, Seek, SeekFrom};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use log::warn;
use swampbox_core::error::{ErrorCode, SwampboxError};
use tokio::runtime::Handle as TokioHandle;
use tokio::sync::Notify;

use crate::http::HttpClient;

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
            let mut notified = std::pin::pin!(self.0.1.notified());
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
    // Use `ConnectionAborted` (never `Interrupted`) so standard `read_exact` loops abort immediately.
    io::Error::new(io::ErrorKind::ConnectionAborted, "cancelled")
}

fn is_expired_status(status: u16) -> bool {
    status == 403 || status == 410
}

pub(crate) struct HttpRangeSource {
    client: HttpClient,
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
        client: HttpClient,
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
            let cancel_for_cb = cancel.clone();
            let res = self.rt.block_on(async {
                let fetch_fut = async {
                    let resp = self
                        .client
                        .get(&self.url)
                        .timeout(Duration::from_secs(20))
                        .header("User-Agent", &self.user_agent)
                        .header("Range", &range_hdr)
                        .send_cancellable(move || cancel_for_cb.is_cancelled())
                        .await
                        .map_err(|e| {
                            if e.cancelled {
                                cancelled_io_err()
                            } else {
                                io::Error::other(e.to_string())
                            }
                        })?;

                    let status = resp.status;
                    if status == 416 {
                        return Ok((Vec::new(), self.total_len));
                    }
                    if is_expired_status(status) {
                        return Err(io::Error::new(
                            io::ErrorKind::PermissionDenied,
                            format!("HTTP {status}"),
                        ));
                    }
                    if !resp.is_success() {
                        return Err(io::Error::other(format!("HTTP {status}")));
                    }

                    let total = parse_content_range_total(resp.header("content-range"))
                        .or_else(|| (status == 200).then(|| resp.content_length()).flatten());

                    Ok((resp.body, total))
                };

                match crate::select2(cancel.cancelled(), fetch_fut).await {
                    crate::Either::Left(()) => {
                        self.client.wakeup();
                        Err(cancelled_io_err())
                    }
                    crate::Either::Right(out) => out,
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
                            matches!(
                                crate::select2(cancel.cancelled(), tokio::time::sleep(backoff))
                                    .await,
                                crate::Either::Left(())
                            )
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

#[cfg(test)]
mod tests {
    use super::*;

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
        assert!(is_expired_status(403));
        assert!(is_expired_status(410));
        assert!(!is_expired_status(200));
        assert!(!is_expired_status(500));
    }

    #[test]
    fn cancelled_range_source_exits_without_spinning() {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let cancel = CancelToken::new();
        cancel.cancel();
        let mut src = HttpRangeSource {
            client: HttpClient::new(),
            rt: rt.handle().clone(),
            url: "http://127.0.0.1:1/unused".to_string(),
            user_agent: "test".to_string(),
            cancel,
            pos: 0,
            total_len: Some(1024),
            buf: Vec::new(),
            buf_start: 0,
        };
        let mut byte = [0u8; 1];
        let err = src.read(&mut byte).unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::ConnectionAborted);
    }

    #[test]
    fn loopback_range_source_streams_multichunk_seeks_and_handles_errors() {
        use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
        use tokio::net::TcpListener;

        // Run the daemon's current_thread Tokio runtime on a background thread, matching production
        // where `HttpRangeSource` runs on the audio thread and calls `rt_handle.block_on(...)`.
        let (addr_tx, addr_rx) = std::sync::mpsc::channel();
        let (stop_tx, stop_rx) = tokio::sync::oneshot::channel::<()>();

        // Deterministic 600 KB payload (> 2 chunks of 256 KB).
        let payload: Arc<Vec<u8>> = Arc::new((0..600_000u32).map(|i| (i % 251) as u8).collect());
        let srv_payload = Arc::clone(&payload);

        let rt_thread = std::thread::spawn(move || {
            let rt = tokio::runtime::Builder::new_current_thread()
                .enable_all()
                .build()
                .unwrap();
            let handle = rt.handle().clone();
            rt.block_on(async move {
                let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
                let addr = listener.local_addr().unwrap();
                let server_task = tokio::spawn(async move {
                    while let Ok((mut sock, _)) = listener.accept().await {
                        let data = Arc::clone(&srv_payload);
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
                                let mut range_hdr: Option<String> = None;
                                loop {
                                    let mut h = String::new();
                                    let n = reader.read_line(&mut h).await.unwrap_or(0);
                                    if n == 0 || h == "\r\n" || h == "\n" {
                                        break;
                                    }
                                    if let Some((k, v)) = h.split_once(':')
                                        && k.trim().eq_ignore_ascii_case("range")
                                    {
                                        range_hdr = Some(v.trim().to_string());
                                    }
                                }
                                if path == "/expired" {
                                    let _ = reader
                                        .get_mut()
                                        .write_all(
                                            b"HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n",
                                        )
                                        .await;
                                    continue;
                                }
                                if path == "/gone" {
                                    let _ = reader
                                        .get_mut()
                                        .write_all(b"HTTP/1.1 410 Gone\r\nContent-Length: 0\r\n\r\n")
                                        .await;
                                    continue;
                                }
                                let total = data.len();
                                let (start, end) = range_hdr
                                    .as_deref()
                                    .and_then(|r| r.strip_prefix("bytes="))
                                    .and_then(|r| r.split_once('-'))
                                    .map_or((0, total - 1), |(a, b)| {
                                        let s: usize = a.parse().unwrap_or(0);
                                        let e: usize = b.parse().unwrap_or(total - 1).min(total - 1);
                                        (s, e)
                                    });
                                if start >= total {
                                    let resp = format!(
                                        "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */{total}\r\nContent-Length: 0\r\n\r\n"
                                    );
                                    let _ = reader.get_mut().write_all(resp.as_bytes()).await;
                                    continue;
                                }
                                let slice = &data[start..=end];
                                let resp = format!(
                                    "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes {start}-{end}/{total}\r\nContent-Length: {}\r\n\r\n",
                                    slice.len()
                                );
                                if reader.get_mut().write_all(resp.as_bytes()).await.is_err()
                                    || reader.get_mut().write_all(slice).await.is_err()
                                {
                                    break;
                                }
                            }
                        });
                    }
                });
                let _ = addr_tx.send((addr, handle));
                let _ = stop_rx.await;
                server_task.abort();
            });
        });
        let (addr, rt_handle) = addr_rx.recv().unwrap();

        let client = HttpClient::new();
        let mut src = HttpRangeSource::open(
            client.clone(),
            rt_handle.clone(),
            format!("http://{addr}/track"),
            "SwampboxTest/1".into(),
            CancelToken::new(),
        )
        .unwrap();

        // Read entire 600 KB across multiple 256 KB HTTP range chunks.
        let mut got = Vec::new();
        src.read_to_end(&mut got).unwrap();
        assert_eq!(got, *payload);

        // Seek backwards into chunk 1, then near end via SeekFrom::End.
        assert_eq!(src.seek(SeekFrom::Start(300_000)).unwrap(), 300_000);
        let mut mid = [0u8; 64];
        src.read_exact(&mut mid).unwrap();
        assert_eq!(&mid, &payload[300_000..300_064]);

        assert_eq!(src.seek(SeekFrom::End(-32)).unwrap(), 600_000 - 32);
        let mut tail = [0u8; 32];
        src.read_exact(&mut tail).unwrap();
        assert_eq!(&tail, &payload[600_000 - 32..]);

        // Past-EOF read returns 0 cleanly.
        let mut extra = [0u8; 8];
        assert_eq!(src.read(&mut extra).unwrap(), 0);

        // 403 and 410 map to TrackErr::Expired (auto-heal trigger).
        for ep in ["/expired", "/gone"] {
            let err = HttpRangeSource::open(
                client.clone(),
                rt_handle.clone(),
                format!("http://{addr}{ep}"),
                "SwampboxTest/1".into(),
                CancelToken::new(),
            )
            .err()
            .expect("expected error");
            assert!(matches!(err, TrackErr::Expired(_)), "got {err:?}");
        }

        let _ = stop_tx.send(());
        let _ = rt_thread.join();
    }
}
