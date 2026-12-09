use std::fs;
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, RecvTimeoutError};
use std::sync::{Arc, Mutex as StdMutex};
use std::thread;
use std::time::{Duration, Instant};

use reqwest::header;
use rquickjs::{CatchResultExt, Context, Function, Runtime};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::sync::{Mutex, oneshot};
use tracing::{debug, info, warn};

use crate::auth::{CHROME_UA, YTM_ORIGIN};

const SOLVER_LIB_JS: &str = include_str!("../assets/ejs/yt.solver.lib.min.js");
const SOLVER_CORE_JS: &str = include_str!("../assets/ejs/yt.solver.core.min.js");
const PLAYER_META_TTL: Duration = Duration::from_hours(6);
const WORKER_IDLE_TTL: Duration = Duration::from_secs(30);
const WORKER_THREAD_STACK: usize = 8 * 1024 * 1024;
const QJS_MAX_STACK: usize = 4 * 1024 * 1024;
const QJS_MEMORY_LIMIT: usize = 256 * 1024 * 1024;

const BOOTSTRAP_PRELUDE_JS: &str = r"
if (typeof globalThis.console === 'undefined') {
  const noop = () => {};
  globalThis.console = { log: noop, warn: noop, error: noop, info: noop, debug: noop };
}
if (typeof globalThis.structuredClone === 'undefined') {
  globalThis.structuredClone = function structuredClone(val) {
    if (val === null || typeof val !== 'object') return val;
    if (Array.isArray(val)) return val.map(structuredClone);
    if (val instanceof RegExp) return new RegExp(val.source, val.flags);
    if (val instanceof Date) return new Date(val.getTime());
    const out = {};
    for (const k of Object.keys(val)) {
      out[k] = structuredClone(val[k]);
    }
    return out;
  };
}
";

const BOOTSTRAP_WIRE_LIB_JS: &str = r"
const __l = lib.lib || lib.default || lib;
Object.assign(globalThis, __l);
globalThis.require = (m) => __l[m];
";

const BOOTSTRAP_HANDLER_JS: &str = r"
const __jsc = jsc.default || jsc;
let __preprocessed = '';
let __loadedKey = '';

globalThis.__swampbox_handle = function(rawReq) {
  try {
    const req = JSON.parse(rawReq);
    if (req.op === 'preprocess') {
      const res = __jsc({
        type: 'player',
        player: req.player,
        requests: [],
        output_preprocessed: true,
      });
      if (res.type !== 'result' || !res.preprocessed_player) {
        return JSON.stringify({ ok: false, error: res.error || 'preprocess failed' });
      }
      __preprocessed = res.preprocessed_player;
      __loadedKey = req.cache_key || '';
      return JSON.stringify({ ok: true, preprocessed: __preprocessed });
    }
    if (req.op === 'solve') {
      if (typeof req.preprocessed === 'string' && req.preprocessed.length > 0) {
        __preprocessed = req.preprocessed;
        __loadedKey = req.cache_key || '';
      }
      if (!__preprocessed) {
        return JSON.stringify({ ok: false, error: 'no preprocessed player loaded' });
      }
      const requests = [];
      if (req.n) requests.push({ type: 'n', challenges: [req.n] });
      if (req.sig) requests.push({ type: 'sig', challenges: [req.sig] });
      const res = __jsc({
        type: 'preprocessed',
        preprocessed_player: __preprocessed,
        requests,
      });
      if (res.type !== 'result') {
        return JSON.stringify({ ok: false, error: res.error || 'solve failed' });
      }
      let outN = null;
      let outSig = null;
      for (const item of (res.responses || [])) {
        if (item.type === 'result' && item.data) {
          if (req.n && item.data[req.n]) outN = item.data[req.n];
          if (req.sig && item.data[req.sig]) outSig = item.data[req.sig];
        } else if (item.type === 'error') {
          return JSON.stringify({ ok: false, error: item.error || 'challenge error' });
        }
      }
      return JSON.stringify({ ok: true, n: outN, sig: outSig });
    }
    return JSON.stringify({ ok: false, error: 'unknown op' });
  } catch (err) {
    const msg = err && err.message ? err.message : String(err);
    return JSON.stringify({ ok: false, error: msg });
  }
};
";

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct PlayerMeta {
    pub js_hash: String,
    pub sts: u64,
    pub preprocessed_path: PathBuf,
}

struct CachedMeta {
    meta: PlayerMeta,
    checked_at: Instant,
}

enum WorkerJob {
    Preprocess {
        cache_key: String,
        player_js: String,
        reply: oneshot::Sender<Result<String>>,
    },
    Solve {
        cache_key: String,
        preprocessed_path: PathBuf,
        n_val: Option<String>,
        sig_val: Option<String>,
        reply: oneshot::Sender<Result<(Option<String>, Option<String>)>>,
    },
}

/// Official `yt-dlp/ejs` solver driven by an embedded, idle-exiting QuickJS (`rquickjs`) thread.
/// Zero Node.js, zero Python, zero `yt-dlp` CLI, and 0 MB JS heap 30s after the last track solve.
#[derive(Debug, Clone)]
pub struct EjsSolver {
    cache_dir: PathBuf,
    meta: Arc<Mutex<Option<CachedMeta>>>,
    worker_tx: Arc<StdMutex<Option<mpsc::Sender<WorkerJob>>>>,
}

impl std::fmt::Debug for CachedMeta {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("CachedMeta")
            .field("js_hash", &self.meta.js_hash)
            .field("sts", &self.meta.sts)
            .finish_non_exhaustive()
    }
}

impl EjsSolver {
    pub fn new(cache_dir: &Path) -> Self {
        Self {
            cache_dir: cache_dir.join("ejs"),
            meta: Arc::new(Mutex::new(None)),
            worker_tx: Arc::new(StdMutex::new(None)),
        }
    }

    pub async fn invalidate(&self) {
        *self.meta.lock().await = None;
    }

    /// Ensure we have the current YouTube Music `base.js` preprocessed and `sts` extracted.
    pub async fn ensure_player(&self, http: &reqwest::Client, cookies: &str) -> Result<PlayerMeta> {
        {
            let guard = self.meta.lock().await;
            if let Some(cached) = guard.as_ref()
                && cached.checked_at.elapsed() < PLAYER_META_TTL
                && cached.meta.preprocessed_path.is_file()
            {
                return Ok(cached.meta.clone());
            }
        }

        fs::create_dir_all(&self.cache_dir)?;

        let mut req = http
            .get(format!("{YTM_ORIGIN}/"))
            .timeout(Duration::from_secs(12))
            .header(header::USER_AGENT, CHROME_UA);
        if !cookies.is_empty() {
            req = req.header(header::COOKIE, cookies);
        }
        let html = req
            .send()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("ytm html: {e}")))?
            .text()
            .await
            .map_err(|e| {
                SwampboxError::new(ErrorCode::AudioFailed, format!("ytm html body: {e}"))
            })?;

        let js_path = extract_js_url(&html).ok_or_else(|| {
            SwampboxError::new(
                ErrorCode::AudioFailed,
                "could not locate YouTube player JS URL",
            )
        })?;
        let js_hash = extract_player_hash(&js_path);
        let pre_path = self.cache_dir.join(format!("{js_hash}.pre.js"));
        let meta_path = self.cache_dir.join(format!("{js_hash}.meta.json"));

        // Fast path: already preprocessed this exact base.js version on disk!
        if pre_path.is_file()
            && let Ok(raw_meta) = fs::read_to_string(&meta_path)
            && let Ok(saved) = serde_json::from_str::<PlayerMeta>(&raw_meta)
        {
            debug!(
                "reusing disk-cached preprocessed player {js_hash} (sts={})",
                saved.sts
            );
            *self.meta.lock().await = Some(CachedMeta {
                meta: saved.clone(),
                checked_at: Instant::now(),
            });
            return Ok(saved);
        }

        let js_url = if js_path.starts_with("http") {
            js_path
        } else {
            format!("{YTM_ORIGIN}{js_path}")
        };
        info!("downloading YouTube player JS ({js_hash}) for one-time EJS preprocess");
        let base_js = http
            .get(&js_url)
            .timeout(Duration::from_secs(20))
            .header(header::USER_AGENT, CHROME_UA)
            .send()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("base.js http: {e}")))?
            .text()
            .await
            .map_err(|e| {
                SwampboxError::new(ErrorCode::AudioFailed, format!("base.js body: {e}"))
            })?;

        let sts = extract_sts(&base_js).unwrap_or(20000);
        let preprocessed = self.preprocess_player(js_hash.clone(), base_js).await?;
        fs::write(&pre_path, &preprocessed)?;

        let meta = PlayerMeta {
            js_hash,
            sts,
            preprocessed_path: pre_path,
        };
        let _ = fs::write(&meta_path, serde_json::to_vec(&meta)?);
        *self.meta.lock().await = Some(CachedMeta {
            meta: meta.clone(),
            checked_at: Instant::now(),
        });
        Ok(meta)
    }

    async fn preprocess_player(&self, cache_key: String, player_js: String) -> Result<String> {
        let (tx, rx) = oneshot::channel();
        self.dispatch(WorkerJob::Preprocess {
            cache_key,
            player_js,
            reply: tx,
        })?;
        tokio::time::timeout(Duration::from_secs(45), rx)
            .await
            .map_err(|_| SwampboxError::new(ErrorCode::AudioFailed, "ejs preprocess timed out"))?
            .map_err(|_| {
                SwampboxError::new(ErrorCode::AudioFailed, "ejs worker exited unexpectedly")
            })?
    }

    /// Solve `n` and/or `sig` challenges using the embedded QuickJS worker.
    pub async fn solve(
        &self,
        meta: &PlayerMeta,
        n_val: Option<&str>,
        sig_val: Option<&str>,
    ) -> Result<(Option<String>, Option<String>)> {
        if n_val.is_none() && sig_val.is_none() {
            return Ok((None, None));
        }
        let (tx, rx) = oneshot::channel();
        self.dispatch(WorkerJob::Solve {
            cache_key: meta.js_hash.clone(),
            preprocessed_path: meta.preprocessed_path.clone(),
            n_val: n_val.map(str::to_string),
            sig_val: sig_val.map(str::to_string),
            reply: tx,
        })?;
        tokio::time::timeout(Duration::from_secs(20), rx)
            .await
            .map_err(|_| SwampboxError::new(ErrorCode::AudioFailed, "ejs solve timed out"))?
            .map_err(|_| {
                SwampboxError::new(ErrorCode::AudioFailed, "ejs worker exited unexpectedly")
            })?
    }

    fn dispatch(&self, job: WorkerJob) -> Result<()> {
        let mut guard = self
            .worker_tx
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);

        if let Some(tx) = guard.as_ref() {
            match tx.send(job) {
                Ok(()) => return Ok(()),
                Err(mpsc::SendError(unsent)) => {
                    *guard = None;
                    let new_tx = spawn_quickjs_worker()?;
                    new_tx.send(unsent).map_err(|_| {
                        SwampboxError::new(ErrorCode::AudioFailed, "ejs worker failed to start")
                    })?;
                    *guard = Some(new_tx);
                    return Ok(());
                }
            }
        }

        let new_tx = spawn_quickjs_worker()?;
        new_tx.send(job).map_err(|_| {
            SwampboxError::new(ErrorCode::AudioFailed, "ejs worker failed to start")
        })?;
        *guard = Some(new_tx);
        Ok(())
    }
}

fn spawn_quickjs_worker() -> Result<mpsc::Sender<WorkerJob>> {
    let (tx, rx) = mpsc::channel::<WorkerJob>();
    thread::Builder::new()
        .name("swampbox-ejs".to_string())
        .stack_size(WORKER_THREAD_STACK)
        .spawn(move || run_quickjs_worker(&rx))
        .map_err(|e| {
            SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("spawn quickjs ejs thread: {e}"),
            )
        })?;
    debug!("spawned idle-exiting embedded QuickJS EJS worker thread");
    Ok(tx)
}

#[cfg(target_env = "gnu")]
#[allow(unsafe_code)]
unsafe extern "C" {
    fn malloc_trim(pad: usize) -> std::ffi::c_int;
}

#[inline]
#[allow(unsafe_code)]
fn trim_heap() {
    #[cfg(target_env = "gnu")]
    unsafe {
        let _ = malloc_trim(0);
    }
}

fn run_quickjs_worker(rx: &mpsc::Receiver<WorkerJob>) {
    {
        let engine = match QuickJsEngine::new() {
            Ok(engine) => engine,
            Err(err) => {
                warn!("failed to initialize embedded QuickJS EJS engine: {err}");
                // Drain any already-queued job so callers receive the real error immediately.
                while let Ok(job) = rx.try_recv() {
                    let msg = err.to_string();
                    match job {
                        WorkerJob::Preprocess { reply, .. } => {
                            let _ =
                                reply.send(Err(SwampboxError::new(ErrorCode::AudioFailed, msg)));
                        }
                        WorkerJob::Solve { reply, .. } => {
                            let _ =
                                reply.send(Err(SwampboxError::new(ErrorCode::AudioFailed, msg)));
                        }
                    }
                }
                return;
            }
        };

        let mut loaded_key = String::new();
        loop {
            match rx.recv_timeout(WORKER_IDLE_TTL) {
                Ok(WorkerJob::Preprocess {
                    cache_key,
                    player_js,
                    reply,
                }) => {
                    let started = Instant::now();
                    let res = engine.preprocess(&cache_key, &player_js);
                    drop(player_js);
                    engine.gc();
                    trim_heap();
                    if res.is_ok() {
                        loaded_key = cache_key;
                        debug!(
                            "QuickJS EJS preprocess completed in {}ms",
                            started.elapsed().as_millis()
                        );
                    }
                    let _ = reply.send(res);
                }
                Ok(WorkerJob::Solve {
                    cache_key,
                    preprocessed_path,
                    n_val,
                    sig_val,
                    reply,
                }) => {
                    let started = Instant::now();
                    let preprocessed = if loaded_key == cache_key {
                        None
                    } else {
                        match fs::read_to_string(&preprocessed_path) {
                            Ok(s) => Some(s),
                            Err(e) => {
                                let _ = reply.send(Err(SwampboxError::new(
                                    ErrorCode::AudioFailed,
                                    format!("read preprocessed player: {e}"),
                                )));
                                continue;
                            }
                        }
                    };
                    let res = engine.solve(
                        &cache_key,
                        preprocessed.as_deref(),
                        n_val.as_deref(),
                        sig_val.as_deref(),
                    );
                    drop(preprocessed);
                    engine.gc();
                    trim_heap();
                    if res.is_ok() {
                        loaded_key = cache_key;
                        debug!(
                            "QuickJS EJS solve completed in {}ms",
                            started.elapsed().as_millis()
                        );
                    }
                    let _ = reply.send(res);
                }
                Err(RecvTimeoutError::Timeout | RecvTimeoutError::Disconnected) => {
                    debug!("QuickJS EJS worker idle-exited (0 MB JS heap)");
                    break;
                }
            }
        }
    }
    // Explicitly return freed QuickJS heap pages to the OS after Runtime/Context drop.
    trim_heap();
}

struct QuickJsEngine {
    runtime: Runtime,
    context: Context,
}

impl QuickJsEngine {
    fn gc(&self) {
        self.runtime.run_gc();
    }

    fn new() -> Result<Self> {
        let runtime = Runtime::new().map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("quickjs runtime: {e}"))
        })?;
        runtime.set_max_stack_size(QJS_MAX_STACK);
        runtime.set_memory_limit(QJS_MEMORY_LIMIT);

        let context = Context::full(&runtime).map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("quickjs context: {e}"))
        })?;

        context.with(|ctx| -> Result<()> {
            for (label, script) in [
                ("prelude", BOOTSTRAP_PRELUDE_JS),
                ("yt.solver.lib", SOLVER_LIB_JS),
                ("wire_lib", BOOTSTRAP_WIRE_LIB_JS),
                ("yt.solver.core", SOLVER_CORE_JS),
                ("handler", BOOTSTRAP_HANDLER_JS),
            ] {
                ctx.eval::<(), _>(script).catch(&ctx).map_err(|e| {
                    SwampboxError::new(
                        ErrorCode::AudioFailed,
                        format!("quickjs bootstrap ({label}): {e}"),
                    )
                })?;
            }
            Ok(())
        })?;

        Ok(Self { runtime, context })
    }

    fn call_handler(&self, payload: &Value) -> Result<Value> {
        let raw_req = serde_json::to_string(payload)?;
        let raw_resp: String = self.context.with(|ctx| {
            let func: Function =
                ctx.globals()
                    .get("__swampbox_handle")
                    .catch(&ctx)
                    .map_err(|e| {
                        SwampboxError::new(
                            ErrorCode::AudioFailed,
                            format!("quickjs missing handler: {e}"),
                        )
                    })?;
            func.call::<_, String>((raw_req,)).catch(&ctx).map_err(|e| {
                SwampboxError::new(ErrorCode::AudioFailed, format!("quickjs call: {e}"))
            })
        })?;

        let val: Value = serde_json::from_str(&raw_resp).map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("quickjs json: {e}"))
        })?;
        if val.get("ok").and_then(Value::as_bool) == Some(true) {
            return Ok(val);
        }
        let err_msg = val
            .get("error")
            .and_then(Value::as_str)
            .unwrap_or("ejs solve failed");
        Err(SwampboxError::new(ErrorCode::AudioFailed, err_msg))
    }

    fn preprocess(&self, cache_key: &str, player_js: &str) -> Result<String> {
        let resp = self.call_handler(&json!({
            "op": "preprocess",
            "cache_key": cache_key,
            "player": player_js,
        }))?;
        resp.get("preprocessed")
            .and_then(Value::as_str)
            .map(str::to_string)
            .ok_or_else(|| {
                SwampboxError::new(
                    ErrorCode::AudioFailed,
                    "ejs preprocess returned empty output",
                )
            })
    }

    fn solve(
        &self,
        cache_key: &str,
        preprocessed: Option<&str>,
        n_val: Option<&str>,
        sig_val: Option<&str>,
    ) -> Result<(Option<String>, Option<String>)> {
        let resp = self.call_handler(&json!({
            "op": "solve",
            "cache_key": cache_key,
            "preprocessed": preprocessed,
            "n": n_val,
            "sig": sig_val,
        }))?;
        let out_n = resp.get("n").and_then(Value::as_str).map(str::to_string);
        let out_sig = resp.get("sig").and_then(Value::as_str).map(str::to_string);
        Ok((out_n, out_sig))
    }
}

fn extract_js_url(html: &str) -> Option<String> {
    for needle in ["\"PLAYER_JS_URL\":\"", "\"jsUrl\":\""] {
        if let Some(idx) = html.find(needle) {
            let rest = &html[idx + needle.len()..];
            if let Some(end) = rest.find('"') {
                return Some(rest[..end].replace("\\/", "/"));
            }
        }
    }
    None
}

fn extract_player_hash(js_path: &str) -> String {
    if let Some(idx) = js_path.find("/s/player/") {
        let rest = &js_path[idx + "/s/player/".len()..];
        if let Some(slash) = rest.find('/') {
            let hash = &rest[..slash];
            if !hash.is_empty() && hash.bytes().all(|b| b.is_ascii_alphanumeric()) {
                return hash.to_string();
            }
        }
    }
    "default".to_string()
}

fn extract_sts(base_js: &str) -> Option<u64> {
    let idx = base_js.find("signatureTimestamp:")?;
    let rest = &base_js[idx + "signatureTimestamp:".len()..];
    let digits: String = rest
        .chars()
        .skip_while(char::is_ascii_whitespace)
        .take_while(char::is_ascii_digit)
        .collect();
    digits.parse().ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn extracts_js_url_hash_and_sts() {
        let html =
            r#"{"PLAYER_JS_URL":"\/s\/player\/abcd1234\/player_ias.vflset\/en_US\/base.js"}"#;
        let url = extract_js_url(html).unwrap();
        assert_eq!(url, "/s/player/abcd1234/player_ias.vflset/en_US/base.js");
        assert_eq!(extract_player_hash(&url), "abcd1234");
        assert_eq!(extract_sts("foo,signatureTimestamp:20789,bar"), Some(20789));
    }

    #[test]
    fn embedded_quickjs_loads_ejs_and_solves_preprocessed_challenges() {
        let engine = QuickJsEngine::new().expect("QuickJS should load yt-dlp/ejs bundles");
        let mock_preprocessed = r"
            _result.n = (val) => 'solved_n_' + val;
            _result.sig = (val) => val.split('').reverse().join('');
        ";
        let (out_n, out_sig) = engine
            .solve(
                "test-key",
                Some(mock_preprocessed),
                Some("abc123"),
                Some("xyz"),
            )
            .expect("QuickJS should solve n and sig challenges");
        assert_eq!(out_n.as_deref(), Some("solved_n_abc123"));
        assert_eq!(out_sig.as_deref(), Some("zyx"));

        // Second call reuses cached preprocessed player inside QuickJS without re-sending it.
        let (out_n2, out_sig2) = engine
            .solve("test-key", None, Some("second"), None)
            .expect("QuickJS should reuse cached preprocessed player");
        assert_eq!(out_n2.as_deref(), Some("solved_n_second"));
        assert_eq!(out_sig2, None);
    }

    #[tokio::test]
    async fn ejs_solver_dispatches_to_quickjs_worker_thread() {
        let tmp = tempfile::tempdir().unwrap();
        let pre_path = tmp.path().join("mock.pre.js");
        fs::write(
            &pre_path,
            "_result.n = (v) => 'n:' + v; _result.sig = (v) => 's:' + v;",
        )
        .unwrap();
        let solver = EjsSolver::new(tmp.path());
        let meta = PlayerMeta {
            js_hash: "mockhash".to_string(),
            sts: 20000,
            preprocessed_path: pre_path,
        };
        let (n, sig) = solver
            .solve(&meta, Some("hello"), Some("world"))
            .await
            .unwrap();
        assert_eq!(n.as_deref(), Some("n:hello"));
        assert_eq!(sig.as_deref(), Some("s:world"));
    }

    #[tokio::test]
    #[ignore = "hits live YouTube Music to verify real base.js preprocess and n-challenge solve"]
    async fn live_youtube_base_js_preprocess_and_solve() {
        let tmp = tempfile::tempdir().unwrap();
        let solver = EjsSolver::new(tmp.path());
        let http = reqwest::Client::new();

        let t0 = Instant::now();
        let meta = solver
            .ensure_player(&http, "")
            .await
            .expect("live ensure_player + QuickJS preprocess should succeed");
        let pre_ms = t0.elapsed().as_millis();

        let t1 = Instant::now();
        let (solved_n, _) = solver
            .solve(&meta, Some("test_n_challenge_12345"), None)
            .await
            .expect("live QuickJS n-challenge solve should succeed");
        let solve_ms = t1.elapsed().as_millis();

        let out = solved_n.expect("solved n should be Some");
        assert!(!out.is_empty() && out != "test_n_challenge_12345");
        eprintln!(
            "LIVE OK: hash={} sts={} preprocess={}ms solve={}ms out={out}",
            meta.js_hash, meta.sts, pre_ms, solve_ms
        );
    }
}
