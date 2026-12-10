use std::fs;
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, RecvTimeoutError};
use std::sync::{Arc, Mutex as StdMutex};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use crate::http::HttpClient;
use crate::qjs::QjsRuntime;
use crate::zlib::gunzip;
use log::{debug, info, warn};
use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::sha1_hex;
use tokio::sync::{Mutex, oneshot};

use crate::auth::{CHROME_UA, YTM_ORIGIN};
use crate::trim_heap;

const SOLVER_LIB_JS_GZ: &[u8] =
    include_bytes!(concat!(env!("OUT_DIR"), "/yt.solver.lib.min.js.gz"));
const SOLVER_CORE_JS_GZ: &[u8] =
    include_bytes!(concat!(env!("OUT_DIR"), "/yt.solver.core.min.js.gz"));

fn gunzip_str(bytes: &[u8]) -> Result<String> {
    let raw = gunzip(bytes, None).map_err(|e| {
        SwampboxError::new(
            ErrorCode::AudioFailed,
            format!("decompress solver asset: {e:?}"),
        )
    })?;
    String::from_utf8(raw).map_err(|e| {
        SwampboxError::new(
            ErrorCode::AudioFailed,
            format!("decode solver asset utf8: {e}"),
        )
    })
}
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
    for (const k of Object.keys(val)) out[k] = structuredClone(val[k]);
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

globalThis.__swampbox_handle = function(rawReq) {
  try {
    const req = JSON.parse(rawReq);
    if (req.op === 'preprocess') {
      const res = __jsc({ type: 'player', player: req.player, requests: [], output_preprocessed: true });
      if (res.type !== 'result' || !res.preprocessed_player) {
        return JSON.stringify({ ok: false, error: res.error || 'preprocess failed' });
      }
      __preprocessed = res.preprocessed_player;
      return JSON.stringify({ ok: true, preprocessed: __preprocessed });
    }
    if (req.op === 'solve') {
      if (typeof req.preprocessed === 'string' && req.preprocessed.length > 0) {
        __preprocessed = req.preprocessed;
      }
      if (!__preprocessed) {
        return JSON.stringify({ ok: false, error: 'no preprocessed player loaded' });
      }
      const requests = [];
      if (req.n) requests.push({ type: 'n', challenges: [req.n] });
      if (req.sig) requests.push({ type: 'sig', challenges: [req.sig] });
      const res = __jsc({ type: 'preprocessed', preprocessed_player: __preprocessed, requests });
      if (res.type !== 'result') {
        return JSON.stringify({ ok: false, error: res.error || 'solve failed' });
      }
      let outN = null, outSig = null;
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
    return JSON.stringify({ ok: false, error: err && err.message ? err.message : String(err) });
  }
};
";

#[derive(Debug, Clone)]
pub struct PlayerMeta {
    pub js_hash: String,
    pub sts: u64,
    pub preprocessed_path: PathBuf,
}

#[derive(Debug)]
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

impl WorkerJob {
    fn fail(self, msg: String) {
        let err = SwampboxError::new(ErrorCode::AudioFailed, msg);
        match self {
            Self::Preprocess { reply, .. } => {
                let _ = reply.send(Err(err));
            }
            Self::Solve { reply, .. } => {
                let _ = reply.send(Err(err));
            }
        }
    }
}

/// Official `yt-dlp/ejs` solver driven by an embedded, idle-exiting QuickJS (`rquickjs`) thread.
/// Zero Node.js, zero Python, zero `yt-dlp` CLI, and 0 MB JS heap 30s after the last track solve.
#[derive(Debug, Clone)]
pub struct EjsSolver {
    cache_dir: PathBuf,
    meta: Arc<Mutex<Option<CachedMeta>>>,
    worker_tx: Arc<StdMutex<Option<mpsc::Sender<WorkerJob>>>>,
}

impl EjsSolver {
    pub fn new(cache_dir: &Path) -> Self {
        Self {
            cache_dir: cache_dir.join("ejs"),
            meta: Arc::new(Mutex::new(None)),
            worker_tx: Arc::new(StdMutex::new(None)),
        }
    }

    fn latest_meta_path(&self) -> PathBuf {
        self.cache_dir.join("latest.json")
    }

    fn load_disk_latest(&self) -> Option<PlayerMeta> {
        let raw = fs::read_to_string(self.latest_meta_path()).ok()?;
        let val: Value = serde_json::from_str(&raw).ok()?;
        let js_hash = val["js_hash"].as_str()?.to_string();
        let sts = val["sts"].as_u64()?;
        let saved_at = val["saved_at"].as_u64()?;
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_secs();
        if now.saturating_sub(saved_at) >= PLAYER_META_TTL.as_secs() {
            return None;
        }
        let preprocessed_path = self.cache_dir.join(format!("{js_hash}.pre.js"));
        if !preprocessed_path.is_file() {
            return None;
        }
        Some(PlayerMeta {
            js_hash,
            sts,
            preprocessed_path,
        })
    }

    fn save_disk_latest(&self, meta: &PlayerMeta) {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_secs();
        let payload = json!({
            "js_hash": meta.js_hash,
            "sts": meta.sts,
            "saved_at": now,
        });
        let _ = fs::write(self.latest_meta_path(), payload.to_string());
    }

    pub async fn invalidate(&self) {
        *self.meta.lock().await = None;
        let _ = fs::remove_file(self.latest_meta_path());
    }

    /// Ensure we have the current YouTube Music `base.js` preprocessed and `sts` extracted.
    pub async fn ensure_player(&self, http: &HttpClient, cookies: &str) -> Result<PlayerMeta> {
        {
            let guard = self.meta.lock().await;
            if let Some(cached) = guard.as_ref()
                && cached.checked_at.elapsed() < PLAYER_META_TTL
                && cached.meta.preprocessed_path.is_file()
            {
                return Ok(cached.meta.clone());
            }
        }

        // Reuse fresh disk-cached player metadata across daemon restarts without downloading the
        // full music.youtube.com HTML page on the first play/resume critical path.
        if let Some(disk_meta) = self.load_disk_latest() {
            debug!(
                "reusing recent disk player metadata {} (sts={})",
                disk_meta.js_hash, disk_meta.sts
            );
            *self.meta.lock().await = Some(CachedMeta {
                meta: disk_meta.clone(),
                checked_at: Instant::now(),
            });
            return Ok(disk_meta);
        }

        fs::create_dir_all(&self.cache_dir)?;

        let mut req = http
            .get(format!("{YTM_ORIGIN}/"))
            .timeout(Duration::from_secs(12))
            .header("User-Agent", CHROME_UA);
        if !cookies.is_empty() {
            req = req.header("Cookie", cookies);
        }
        let html = req
            .send()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("ytm html: {e}")))?
            .text()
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
        let sts_path = self.cache_dir.join(format!("{js_hash}.sts"));

        if pre_path.is_file()
            && let Ok(raw_sts) = fs::read_to_string(&sts_path)
            && let Ok(sts) = raw_sts.trim().parse::<u64>()
        {
            debug!("reusing disk-cached preprocessed player {js_hash} (sts={sts})");
            let saved = PlayerMeta {
                js_hash,
                sts,
                preprocessed_path: pre_path,
            };
            self.save_disk_latest(&saved);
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
            .header("User-Agent", CHROME_UA)
            .send()
            .await
            .map_err(|e| SwampboxError::new(ErrorCode::AudioFailed, format!("base.js http: {e}")))?
            .text()
            .map_err(|e| {
                SwampboxError::new(ErrorCode::AudioFailed, format!("base.js body: {e}"))
            })?;

        let sts = extract_sts(&base_js).unwrap_or(20000);
        let preprocessed = self
            .run_job(Duration::from_secs(45), "preprocess", |reply| {
                WorkerJob::Preprocess {
                    cache_key: js_hash.clone(),
                    player_js: base_js,
                    reply,
                }
            })
            .await?;
        fs::write(&pre_path, &preprocessed)?;
        let _ = fs::write(&sts_path, sts.to_string());

        let meta = PlayerMeta {
            js_hash,
            sts,
            preprocessed_path: pre_path,
        };
        self.save_disk_latest(&meta);
        *self.meta.lock().await = Some(CachedMeta {
            meta: meta.clone(),
            checked_at: Instant::now(),
        });
        Ok(meta)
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
        self.run_job(Duration::from_secs(20), "solve", |reply| WorkerJob::Solve {
            cache_key: meta.js_hash.clone(),
            preprocessed_path: meta.preprocessed_path.clone(),
            n_val: n_val.map(str::to_string),
            sig_val: sig_val.map(str::to_string),
            reply,
        })
        .await
    }

    async fn run_job<T>(
        &self,
        limit: Duration,
        op: &str,
        make: impl FnOnce(oneshot::Sender<Result<T>>) -> WorkerJob,
    ) -> Result<T> {
        let (tx, rx) = oneshot::channel();
        self.dispatch(make(tx))?;
        tokio::time::timeout(limit, rx)
            .await
            .map_err(|_| SwampboxError::new(ErrorCode::AudioFailed, format!("ejs {op} timed out")))?
            .map_err(|_| {
                SwampboxError::new(ErrorCode::AudioFailed, "ejs worker exited unexpectedly")
            })?
    }

    fn dispatch(&self, job: WorkerJob) -> Result<()> {
        let mut guard = self
            .worker_tx
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);

        let unsent = match guard.as_ref() {
            Some(tx) => match tx.send(job) {
                Ok(()) => return Ok(()),
                Err(mpsc::SendError(j)) => j,
            },
            None => job,
        };
        let new_tx = spawn_quickjs_worker(self.cache_dir.clone())?;
        new_tx.send(unsent).map_err(|_| {
            SwampboxError::new(ErrorCode::AudioFailed, "ejs worker failed to start")
        })?;
        *guard = Some(new_tx);
        Ok(())
    }
}

fn spawn_quickjs_worker(cache_dir: PathBuf) -> Result<mpsc::Sender<WorkerJob>> {
    let (tx, rx) = mpsc::channel::<WorkerJob>();
    thread::Builder::new()
        .name("swampbox-ejs".to_string())
        .stack_size(WORKER_THREAD_STACK)
        .spawn(move || run_quickjs_worker(&rx, &cache_dir))
        .map_err(|e| {
            SwampboxError::new(
                ErrorCode::AudioFailed,
                format!("spawn quickjs ejs thread: {e}"),
            )
        })?;
    debug!("spawned idle-exiting embedded QuickJS EJS worker thread");
    Ok(tx)
}

fn run_quickjs_worker(rx: &mpsc::Receiver<WorkerJob>, cache_dir: &Path) {
    {
        let engine = match QuickJsEngine::new(Some(cache_dir)) {
            Ok(engine) => engine,
            Err(err) => {
                warn!("failed to initialize embedded QuickJS EJS engine: {err}");
                while let Ok(job) = rx.try_recv() {
                    job.fail(err.to_string());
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
                    let res = engine.preprocess(&player_js);
                    drop(player_js);
                    engine.runtime.run_gc();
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
                        preprocessed.as_deref(),
                        n_val.as_deref(),
                        sig_val.as_deref(),
                    );
                    drop(preprocessed);
                    engine.runtime.run_gc();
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
    trim_heap();
}

const BYTECODE_MAGIC: &[u8; 8] = b"SBQBC01\0";
const BOOTSTRAP_CHUNK_COUNT: usize = 5;

fn bytecode_cache_path(cache_dir: &Path) -> PathBuf {
    let mut key_material = Vec::with_capacity(
        SOLVER_LIB_JS_GZ.len()
            + SOLVER_CORE_JS_GZ.len()
            + BOOTSTRAP_PRELUDE_JS.len()
            + BOOTSTRAP_WIRE_LIB_JS.len()
            + BOOTSTRAP_HANDLER_JS.len()
            + 16,
    );
    key_material.extend_from_slice(b"qjs-0.15-v1:");
    key_material.extend_from_slice(SOLVER_LIB_JS_GZ);
    key_material.extend_from_slice(SOLVER_CORE_JS_GZ);
    key_material.extend_from_slice(BOOTSTRAP_PRELUDE_JS.as_bytes());
    key_material.extend_from_slice(BOOTSTRAP_WIRE_LIB_JS.as_bytes());
    key_material.extend_from_slice(BOOTSTRAP_HANDLER_JS.as_bytes());
    let digest = sha1_hex(&key_material);
    cache_dir.join(format!("solver-{}.qbc", &digest[..12]))
}

fn decode_bytecode_bundle(raw: &[u8]) -> Option<Vec<&[u8]>> {
    if raw.len() < BYTECODE_MAGIC.len() + 4 || &raw[..8] != BYTECODE_MAGIC {
        return None;
    }
    let count = u32::from_le_bytes(raw[8..12].try_into().ok()?) as usize;
    if count != BOOTSTRAP_CHUNK_COUNT {
        return None;
    }
    let mut pos = 12;
    let mut chunks = Vec::with_capacity(count);
    for _ in 0..count {
        let len_bytes: [u8; 4] = raw.get(pos..pos + 4)?.try_into().ok()?;
        pos += 4;
        let len = u32::from_le_bytes(len_bytes) as usize;
        let end = pos.checked_add(len)?;
        chunks.push(raw.get(pos..end)?);
        pos = end;
    }
    if pos != raw.len() {
        return None;
    }
    Some(chunks)
}

fn encode_bytecode_bundle(chunks: &[Vec<u8>]) -> Vec<u8> {
    let total: usize = 12 + chunks.iter().map(|c| 4 + c.len()).sum::<usize>();
    let mut out = Vec::with_capacity(total);
    out.extend_from_slice(BYTECODE_MAGIC);
    out.extend_from_slice(&(chunks.len() as u32).to_le_bytes());
    for chunk in chunks {
        out.extend_from_slice(&(chunk.len() as u32).to_le_bytes());
        out.extend_from_slice(chunk);
    }
    out
}

fn save_bytecode_bundle(cache_dir: &Path, target: &Path, chunks: &[Vec<u8>]) {
    if fs::create_dir_all(cache_dir).is_err() {
        return;
    }
    let encoded = encode_bytecode_bundle(chunks);
    let tmp = target.with_extension("qbc.tmp");
    if fs::write(&tmp, &encoded).is_ok() && fs::rename(&tmp, target).is_ok() {
        // Clean up older solver-*.qbc cache files so disk stays tidy across updates.
        if let Ok(entries) = fs::read_dir(cache_dir) {
            for entry in entries.flatten() {
                let p = entry.path();
                if p != target
                    && let Some(name) = p.file_name().and_then(|n| n.to_str())
                    && name.starts_with("solver-")
                    && p.extension()
                        .is_some_and(|ext| ext.eq_ignore_ascii_case("qbc"))
                {
                    let _ = fs::remove_file(p);
                }
            }
        }
    } else {
        let _ = fs::remove_file(&tmp);
    }
}

struct QuickJsEngine {
    runtime: QjsRuntime,
}

impl QuickJsEngine {
    fn new(cache_dir: Option<&Path>) -> Result<Self> {
        let runtime = QjsRuntime::new(QJS_MAX_STACK, QJS_MEMORY_LIMIT).map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("quickjs runtime: {e}"))
        })?;

        let cache_path = cache_dir.map(bytecode_cache_path);
        if let Some(ref path) = cache_path
            && let Ok(raw) = fs::read(path)
            && let Some(chunks) = decode_bytecode_bundle(&raw)
        {
            let mut loaded_ok = true;
            for chunk in chunks {
                if runtime.eval_bytecode(chunk).is_err() {
                    loaded_ok = false;
                    break;
                }
            }
            if loaded_ok {
                debug!("loaded QuickJS EJS solver from disk bytecode cache");
                return Ok(Self { runtime });
            }
            let _ = fs::remove_file(path);
            // Recreate a clean runtime if a stale/corrupt bytecode blob partially ran.
            return Self::from_source(cache_dir);
        }

        Self::compile_and_load(runtime, cache_dir, cache_path.as_deref())
    }

    fn from_source(cache_dir: Option<&Path>) -> Result<Self> {
        let runtime = QjsRuntime::new(QJS_MAX_STACK, QJS_MEMORY_LIMIT).map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("quickjs runtime: {e}"))
        })?;
        let cache_path = cache_dir.map(bytecode_cache_path);
        Self::compile_and_load(runtime, cache_dir, cache_path.as_deref())
    }

    fn compile_and_load(
        runtime: QjsRuntime,
        cache_dir: Option<&Path>,
        cache_path: Option<&Path>,
    ) -> Result<Self> {
        let solver_lib = gunzip_str(SOLVER_LIB_JS_GZ)?;
        let solver_core = gunzip_str(SOLVER_CORE_JS_GZ)?;
        let mut compiled = Vec::with_capacity(BOOTSTRAP_CHUNK_COUNT);

        for (label, script) in [
            ("prelude", BOOTSTRAP_PRELUDE_JS),
            ("yt.solver.lib", solver_lib.as_str()),
            ("wire_lib", BOOTSTRAP_WIRE_LIB_JS),
            ("yt.solver.core", solver_core.as_str()),
            ("handler", BOOTSTRAP_HANDLER_JS),
        ] {
            let bytecode = runtime.compile_to_bytecode(label, script).map_err(|e| {
                SwampboxError::new(
                    ErrorCode::AudioFailed,
                    format!("quickjs compile ({label}): {e}"),
                )
            })?;
            runtime.eval_bytecode(&bytecode).map_err(|e| {
                SwampboxError::new(
                    ErrorCode::AudioFailed,
                    format!("quickjs bootstrap ({label}): {e}"),
                )
            })?;
            compiled.push(bytecode);
        }

        if let (Some(dir), Some(path)) = (cache_dir, cache_path) {
            save_bytecode_bundle(dir, path, &compiled);
        }

        Ok(Self { runtime })
    }

    fn call_handler(&self, payload: &Value) -> Result<Value> {
        let raw_req = serde_json::to_string(payload)?;
        let raw_resp = self
            .runtime
            .call_global_str("__swampbox_handle", &raw_req)
            .map_err(|e| {
                SwampboxError::new(ErrorCode::AudioFailed, format!("quickjs call: {e}"))
            })?;

        let val: Value = serde_json::from_str(&raw_resp).map_err(|e| {
            SwampboxError::new(ErrorCode::AudioFailed, format!("quickjs json: {e}"))
        })?;
        if val["ok"].as_bool() == Some(true) {
            return Ok(val);
        }
        Err(SwampboxError::new(
            ErrorCode::AudioFailed,
            val["error"].as_str().unwrap_or("ejs solve failed"),
        ))
    }

    fn preprocess(&self, player_js: &str) -> Result<String> {
        let resp = self.call_handler(&json!({ "op": "preprocess", "player": player_js }))?;
        resp["preprocessed"]
            .as_str()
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
        preprocessed: Option<&str>,
        n_val: Option<&str>,
        sig_val: Option<&str>,
    ) -> Result<(Option<String>, Option<String>)> {
        let resp = self.call_handler(&json!({
            "op": "solve",
            "preprocessed": preprocessed,
            "n": n_val,
            "sig": sig_val,
        }))?;
        Ok((
            resp["n"].as_str().map(str::to_string),
            resp["sig"].as_str().map(str::to_string),
        ))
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
        let tmp = crate::test_util::TempDir::new();
        let engine =
            QuickJsEngine::new(Some(tmp.path())).expect("QuickJS should load yt-dlp/ejs bundles");
        assert!(
            bytecode_cache_path(tmp.path()).is_file(),
            "first boot should persist QuickJS bytecode cache"
        );
        let mock_preprocessed = r"
            _result.n = (val) => 'solved_n_' + val;
            _result.sig = (val) => val.split('').reverse().join('');
        ";
        let (out_n, out_sig) = engine
            .solve(Some(mock_preprocessed), Some("abc123"), Some("xyz"))
            .expect("QuickJS should solve n and sig challenges");
        assert_eq!(out_n.as_deref(), Some("solved_n_abc123"));
        assert_eq!(out_sig.as_deref(), Some("zyx"));

        let (out_n2, out_sig2) = engine
            .solve(None, Some("second"), None)
            .expect("QuickJS should reuse cached preprocessed player");
        assert_eq!(out_n2.as_deref(), Some("solved_n_second"));
        assert_eq!(out_sig2, None);

        // Second boot should load cleanly from the disk bytecode cache.
        let cached = QuickJsEngine::new(Some(tmp.path()))
            .expect("QuickJS should reload from disk bytecode cache");
        let (out_n3, _) = cached
            .solve(Some(mock_preprocessed), Some("cached"), None)
            .expect("cached QuickJS engine should solve");
        assert_eq!(out_n3.as_deref(), Some("solved_n_cached"));
    }

    #[test]
    fn ejs_solver_dispatches_to_quickjs_worker_thread() {
        crate::test_util::block_on(async {
            let tmp = crate::test_util::TempDir::new();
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
        });
    }

    #[test]
    fn disk_latest_meta_roundtrips_and_invalidates() {
        crate::test_util::block_on(async {
            let tmp = crate::test_util::TempDir::new();
            let solver = EjsSolver::new(tmp.path());
            fs::create_dir_all(&solver.cache_dir).unwrap();
            let pre_path = solver.cache_dir.join("abc12345.pre.js");
            fs::write(&pre_path, "// preprocessed").unwrap();

            let meta = PlayerMeta {
                js_hash: "abc12345".into(),
                sts: 20500,
                preprocessed_path: pre_path.clone(),
            };
            solver.save_disk_latest(&meta);

            // Fresh solver instance (simulating daemon restart) reuses disk metadata without HTTP.
            let restarted = EjsSolver::new(tmp.path());
            let loaded = restarted.load_disk_latest().expect("disk meta should load");
            assert_eq!(loaded.js_hash, "abc12345");
            assert_eq!(loaded.sts, 20500);
            assert_eq!(loaded.preprocessed_path, pre_path);

            restarted.invalidate().await;
            assert!(restarted.load_disk_latest().is_none());
        });
    }

    #[test]
    #[ignore = "hits live YouTube Music to verify real base.js preprocess and n-challenge solve"]
    fn live_youtube_base_js_preprocess_and_solve() {
        crate::test_util::block_on(async {
            let tmp = crate::test_util::TempDir::new();
            let solver = EjsSolver::new(tmp.path());
            let http = HttpClient::new();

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
        });
    }
}
