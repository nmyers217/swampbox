use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::Arc;
use std::time::{Duration, Instant};

use reqwest::header;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::process::{Child, ChildStdin, ChildStdout, Command};
use tokio::sync::Mutex;
use tracing::{debug, info, warn};

use crate::auth::{CHROME_UA, YTM_ORIGIN};

const SOLVER_LIB_JS: &str = include_str!("../assets/ejs/yt.solver.lib.min.js");
const SOLVER_CORE_JS: &str = include_str!("../assets/ejs/yt.solver.core.min.js");
const PLAYER_META_TTL: Duration = Duration::from_hours(6);

const WORKER_SCRIPT: &str = r"
'use strict';
const fs = require('fs');
const vm = require('vm');
const readline = require('readline');

const [libPath, corePath] = process.argv.slice(2);
const sandbox = { console, URL, URLSearchParams, TextEncoder, TextDecoder, structuredClone };
sandbox.globalThis = sandbox;
vm.createContext(sandbox);
vm.runInContext(fs.readFileSync(libPath, 'utf8'), sandbox);
vm.runInContext('const __l = lib.lib || lib.default || lib; Object.assign(globalThis, __l); globalThis.require = (m) => __l[m];', sandbox);
vm.runInContext(fs.readFileSync(corePath, 'utf8'), sandbox);
const jsc = sandbox.jsc.default || sandbox.jsc;

let preprocessed = '';
let loadedPath = '';
let idleTimer = null;

function bumpIdle() {
  if (idleTimer) clearTimeout(idleTimer);
  idleTimer = setTimeout(() => process.exit(0), 30000);
  if (idleTimer.unref) idleTimer.unref();
}
bumpIdle();

function reply(obj) {
  process.stdout.write(JSON.stringify(obj) + '\n');
}

const rl = readline.createInterface({ input: process.stdin, crlfDelay: Infinity });
rl.on('line', (line) => {
  bumpIdle();
  const trimmed = line.trim();
  if (!trimmed) return;
  try {
    const req = JSON.parse(trimmed);
    if (req.op === 'preprocess') {
      const playerJs = fs.readFileSync(req.player_path, 'utf8');
      const res = jsc({ type: 'player', player: playerJs, requests: [], output_preprocessed: true });
      if (res.type !== 'result' || !res.preprocessed_player) {
        return reply({ ok: false, error: res.error || 'preprocess failed' });
      }
      preprocessed = res.preprocessed_player;
      loadedPath = req.out_path;
      fs.writeFileSync(req.out_path, preprocessed, 'utf8');
      return reply({ ok: true, bytes: preprocessed.length });
    }
    if (req.op === 'load') {
      if (loadedPath !== req.preprocessed_path || !preprocessed) {
        preprocessed = fs.readFileSync(req.preprocessed_path, 'utf8');
        loadedPath = req.preprocessed_path;
      }
      return reply({ ok: true });
    }
    if (req.op === 'solve') {
      if (req.preprocessed_path && (loadedPath !== req.preprocessed_path || !preprocessed)) {
        preprocessed = fs.readFileSync(req.preprocessed_path, 'utf8');
        loadedPath = req.preprocessed_path;
      }
      if (!preprocessed) return reply({ ok: false, error: 'no preprocessed player loaded' });
      const requests = [];
      if (req.n) requests.push({ type: 'n', challenges: [req.n] });
      if (req.sig) requests.push({ type: 'sig', challenges: [req.sig] });
      const res = jsc({ type: 'preprocessed', preprocessed_player: preprocessed, requests });
      if (res.type !== 'result') {
        return reply({ ok: false, error: res.error || 'solve failed' });
      }
      let outN = null;
      let outSig = null;
      for (const item of (res.responses || [])) {
        if (item.type === 'result' && item.data) {
          if (req.n && item.data[req.n]) outN = item.data[req.n];
          if (req.sig && item.data[req.sig]) outSig = item.data[req.sig];
        } else if (item.type === 'error') {
          return reply({ ok: false, error: item.error || 'challenge error' });
        }
      }
      return reply({ ok: true, n: outN, sig: outSig });
    }
    return reply({ ok: false, error: 'unknown op' });
  } catch (err) {
    return reply({ ok: false, error: String(err && err.message ? err.message : err) });
  }
});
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

struct WorkerProc {
    child: Child,
    stdin: ChildStdin,
    stdout: BufReader<ChildStdout>,
}

/// Official `yt-dlp/ejs 0.9.0` solver driven by an idle-exiting Node V8 worker.
/// Zero Python, zero `yt-dlp` CLI, and 0 MB RAM 30s after the last track solve.
#[derive(Debug, Clone)]
pub struct EjsSolver {
    cache_dir: PathBuf,
    meta: Arc<Mutex<Option<CachedMeta>>>,
    worker: Arc<Mutex<Option<WorkerProc>>>,
}

impl std::fmt::Debug for WorkerProc {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("WorkerProc")
            .field("pid", &self.child.id())
            .finish_non_exhaustive()
    }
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
            worker: Arc::new(Mutex::new(None)),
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
        let raw_js_path = self.cache_dir.join(format!("{js_hash}.raw.js"));
        fs::write(&raw_js_path, &base_js)?;

        let pre_res = self
            .worker_rpc(json!({
                "op": "preprocess",
                "player_path": raw_js_path.display().to_string(),
                "out_path": pre_path.display().to_string(),
            }))
            .await;
        let _ = fs::remove_file(&raw_js_path);
        pre_res?;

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

    /// Solve `n` and/or `sig` challenges in ~55ms using the warm (or auto-respawned) Node worker.
    pub async fn solve(
        &self,
        meta: &PlayerMeta,
        n_val: Option<&str>,
        sig_val: Option<&str>,
    ) -> Result<(Option<String>, Option<String>)> {
        if n_val.is_none() && sig_val.is_none() {
            return Ok((None, None));
        }
        let resp = self
            .worker_rpc(json!({
                "op": "solve",
                "preprocessed_path": meta.preprocessed_path.display().to_string(),
                "n": n_val,
                "sig": sig_val,
            }))
            .await?;

        let out_n = resp.get("n").and_then(Value::as_str).map(str::to_string);
        let out_sig = resp.get("sig").and_then(Value::as_str).map(str::to_string);
        Ok((out_n, out_sig))
    }

    async fn worker_rpc(&self, req: Value) -> Result<Value> {
        let mut guard = self.worker.lock().await;
        let mut line = serde_json::to_string(&req)?;
        line.push('\n');

        // Try existing worker; if it idle-exited, transparently respawn once.
        for attempt in 0..2 {
            if guard.is_none() {
                *guard = Some(self.spawn_worker()?);
            }
            let Some(proc) = guard.as_mut() else {
                unreachable!();
            };

            let write_ok = proc.stdin.write_all(line.as_bytes()).await.is_ok()
                && proc.stdin.flush().await.is_ok();
            let mut reply = String::new();
            let read_ok = write_ok
                && matches!(
                    tokio::time::timeout(Duration::from_secs(15), proc.stdout.read_line(&mut reply))
                        .await,
                    Ok(Ok(n)) if n > 0
                );

            if read_ok {
                let val: Value = serde_json::from_str(reply.trim()).map_err(|e| {
                    SwampboxError::new(ErrorCode::AudioFailed, format!("ejs worker json: {e}"))
                })?;
                if val.get("ok").and_then(Value::as_bool) == Some(true) {
                    return Ok(val);
                }
                let err_msg = val
                    .get("error")
                    .and_then(Value::as_str)
                    .unwrap_or("ejs solve failed");
                return Err(SwampboxError::new(ErrorCode::AudioFailed, err_msg));
            }

            // Worker died or idle-exited; drop and retry once.
            if let Some(mut dead) = guard.take() {
                let _ = dead.child.kill().await;
                let _ = dead.child.wait().await;
            }
            if attempt == 1 {
                warn!("ejs worker failed after retry");
            }
        }

        Err(SwampboxError::new(
            ErrorCode::AudioFailed,
            "ejs worker did not respond",
        ))
    }

    fn spawn_worker(&self) -> Result<WorkerProc> {
        fs::create_dir_all(&self.cache_dir)?;
        let lib_path = self.cache_dir.join("yt.solver.lib.min.js");
        let core_path = self.cache_dir.join("yt.solver.core.min.js");
        let worker_path = self.cache_dir.join("worker.cjs");

        ensure_asset(&lib_path, SOLVER_LIB_JS)?;
        ensure_asset(&core_path, SOLVER_CORE_JS)?;
        ensure_asset(&worker_path, WORKER_SCRIPT)?;

        let node = find_node_binary().ok_or_else(|| {
            SwampboxError::new(
                ErrorCode::AudioFailed,
                "node runtime not found (required for yt-dlp/ejs solver)",
            )
        })?;

        let mut child = Command::new(&node)
            .arg(&worker_path)
            .arg(&lib_path)
            .arg(&core_path)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .kill_on_drop(true)
            .spawn()
            .map_err(|e| {
                SwampboxError::new(
                    ErrorCode::AudioFailed,
                    format!("spawn node ejs worker: {e}"),
                )
            })?;

        let stdin = child.stdin.take().ok_or_else(|| {
            SwampboxError::new(ErrorCode::AudioFailed, "ejs worker missing stdin")
        })?;
        let stdout = child.stdout.take().ok_or_else(|| {
            SwampboxError::new(ErrorCode::AudioFailed, "ejs worker missing stdout")
        })?;

        debug!("spawned idle-exiting node EJS worker ({})", node.display());
        Ok(WorkerProc {
            child,
            stdin,
            stdout: BufReader::new(stdout),
        })
    }
}

fn ensure_asset(path: &Path, contents: &str) -> std::io::Result<()> {
    if fs::metadata(path).is_ok_and(|m| m.len() == contents.len() as u64) {
        return Ok(());
    }
    fs::write(path, contents)
}

fn find_node_binary() -> Option<PathBuf> {
    if let Ok(path_var) = env::var("PATH") {
        for dir in env::split_paths(&path_var) {
            let candidate = dir.join("node");
            if candidate.is_file() {
                return Some(candidate);
            }
        }
    }
    let home = env::var_os("HOME").map(PathBuf::from);
    let fallbacks: Vec<PathBuf> = [
        home.as_ref()
            .map(|h| h.join(".local/share/mise/shims/node")),
        home.as_ref().map(|h| h.join(".nvm/current/bin/node")),
        Some(PathBuf::from("/usr/bin/node")),
        Some(PathBuf::from("/usr/local/bin/node")),
    ]
    .into_iter()
    .flatten()
    .collect();
    fallbacks.into_iter().find(|p| p.is_file())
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
}
