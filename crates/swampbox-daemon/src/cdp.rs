use std::collections::HashMap;
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::io::{AsyncBufReadExt, AsyncRead, AsyncWrite, AsyncWriteExt, BufReader};
use tokio::sync::{Mutex, mpsc, oneshot};
use tokio::time::timeout;
use tracing::{debug, warn};

const MAX_CDP_FRAME_BYTES: usize = 32 * 1024 * 1024;

#[derive(Debug, Clone)]
pub struct CdpEvent {
    pub session_id: Option<String>,
    pub method: String,
    pub params: Value,
}

/// Async Chrome DevTools Protocol client over NUL-delimited `--remote-debugging-pipe` streams.
#[derive(Debug, Clone)]
pub struct CdpClient {
    inner: Arc<CdpInner>,
}

#[derive(Debug)]
struct CdpInner {
    next_id: AtomicU64,
    write_tx: mpsc::UnboundedSender<Vec<u8>>,
    pending: Mutex<HashMap<u64, oneshot::Sender<Result<Value>>>>,
}

impl CdpClient {
    /// Attach a CDP client to a reader/writer pair (fds 4 & 3 from Chromium, or duplex streams in tests).
    pub fn from_streams<R, W>(reader: R, mut writer: W) -> (Self, mpsc::UnboundedReceiver<CdpEvent>)
    where
        R: AsyncRead + Unpin + Send + 'static,
        W: AsyncWrite + Unpin + Send + 'static,
    {
        let (write_tx, mut write_rx) = mpsc::unbounded_channel::<Vec<u8>>();
        let (event_tx, event_rx) = mpsc::unbounded_channel::<CdpEvent>();
        let pending: Mutex<HashMap<u64, oneshot::Sender<Result<Value>>>> =
            Mutex::new(HashMap::new());

        let inner = Arc::new(CdpInner {
            next_id: AtomicU64::new(1),
            write_tx,
            pending,
        });

        // Writer task
        tokio::spawn(async move {
            while let Some(frame) = write_rx.recv().await {
                if writer.write_all(&frame).await.is_err() || writer.flush().await.is_err() {
                    break;
                }
            }
        });

        // Reader task (NUL-delimited frames)
        let reader_inner = Arc::clone(&inner);
        tokio::spawn(async move {
            let mut buf_reader = BufReader::new(reader);
            let mut buf = Vec::with_capacity(8192);
            loop {
                buf.clear();
                match buf_reader.read_until(0, &mut buf).await {
                    Ok(0) => break,
                    Ok(_) => {
                        if buf.last() == Some(&0) {
                            buf.pop();
                        }
                        if buf.is_empty() || buf.len() > MAX_CDP_FRAME_BYTES {
                            continue;
                        }
                        let msg: Value = match serde_json::from_slice(&buf) {
                            Ok(v) => v,
                            Err(e) => {
                                warn!("invalid CDP JSON frame: {e}");
                                continue;
                            }
                        };

                        if let Some(id) = msg.get("id").and_then(Value::as_u64) {
                            let tx = reader_inner.pending.lock().await.remove(&id);
                            if let Some(tx) = tx {
                                if let Some(err) = msg.get("error") {
                                    let message = err
                                        .get("message")
                                        .and_then(Value::as_str)
                                        .unwrap_or("cdp error")
                                        .to_string();
                                    let _ = tx.send(Err(SwampboxError::new(
                                        ErrorCode::CdpError,
                                        message,
                                    )));
                                } else {
                                    let res = msg.get("result").cloned().unwrap_or(Value::Null);
                                    let _ = tx.send(Ok(res));
                                }
                            }
                        } else if let Some(method) = msg.get("method").and_then(Value::as_str) {
                            let evt = CdpEvent {
                                session_id: msg
                                    .get("sessionId")
                                    .and_then(Value::as_str)
                                    .map(String::from),
                                method: method.to_string(),
                                params: msg.get("params").cloned().unwrap_or(Value::Null),
                            };
                            let _ = event_tx.send(evt);
                        }
                    }
                    Err(e) => {
                        debug!("CDP reader loop ended: {e}");
                        break;
                    }
                }
            }

            // Fail all pending callers cleanly when pipe closes.
            let mut pending = reader_inner.pending.lock().await;
            for (_, tx) in pending.drain() {
                let _ = tx.send(Err(SwampboxError::new(
                    ErrorCode::CdpError,
                    "CDP pipe closed",
                )));
            }
        });

        (Self { inner }, event_rx)
    }

    /// Send a CDP command and await its reply with a timeout.
    pub async fn send(
        &self,
        method: &str,
        params: Value,
        session_id: Option<&str>,
        timeout_secs: u64,
    ) -> Result<Value> {
        let id = self.inner.next_id.fetch_add(1, Ordering::Relaxed);
        let mut msg = json!({
            "id": id,
            "method": method,
            "params": params,
        });
        if let Some(sid) = session_id {
            msg["sessionId"] = Value::String(sid.to_string());
        }

        let mut bytes = serde_json::to_vec(&msg)?;
        bytes.push(0);

        let (tx, rx) = oneshot::channel();
        self.inner.pending.lock().await.insert(id, tx);

        if self.inner.write_tx.send(bytes).is_err() {
            self.inner.pending.lock().await.remove(&id);
            return Err(SwampboxError::new(ErrorCode::CdpError, "CDP writer closed"));
        }

        match timeout(Duration::from_secs(timeout_secs), rx).await {
            Ok(Ok(res)) => res,
            Ok(Err(_)) => Err(SwampboxError::new(
                ErrorCode::CdpError,
                "CDP response channel dropped",
            )),
            Err(_) => {
                self.inner.pending.lock().await.remove(&id);
                Err(SwampboxError::new(
                    ErrorCode::Timeout,
                    format!("CDP {method} timed out after {timeout_secs}s"),
                ))
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader, duplex};

    #[tokio::test]
    async fn exchanges_nul_delimited_requests_and_events() {
        let (client_read, mut server_write) = duplex(8192);
        let (server_read, client_write) = duplex(8192);

        let (cdp, mut events) = CdpClient::from_streams(client_read, client_write);

        // Fake CDP server task
        let server = tokio::spawn(async move {
            let mut reader = BufReader::new(server_read);
            let mut frame = Vec::new();
            reader.read_until(0, &mut frame).await.unwrap();
            frame.pop();
            let req: Value = serde_json::from_slice(&frame).unwrap();
            assert_eq!(req["method"], "Browser.getVersion");

            // Push an event first
            let mut evt = serde_json::to_vec(&json!({
                "method": "Runtime.bindingCalled",
                "sessionId": "s1",
                "params": { "name": "swampboxPush", "payload": "{\"type\":\"hello\"}" }
            }))
            .unwrap();
            evt.push(0);
            server_write.write_all(&evt).await.unwrap();

            // Then send the command response
            let mut resp = serde_json::to_vec(&json!({
                "id": req["id"],
                "result": { "product": "Chrome/135.0" }
            }))
            .unwrap();
            resp.push(0);
            server_write.write_all(&resp).await.unwrap();
            server_write.flush().await.unwrap();
        });

        let version = cdp
            .send("Browser.getVersion", json!({}), None, 5)
            .await
            .unwrap();
        assert_eq!(version["product"], "Chrome/135.0");

        let evt = events.recv().await.unwrap();
        assert_eq!(evt.method, "Runtime.bindingCalled");
        assert_eq!(evt.session_id.as_deref(), Some("s1"));

        server.await.unwrap();
    }
}
