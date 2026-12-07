use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::Arc;
use std::time::{Duration, Instant};

use serde_json::{Value, json};
use swampbox_core::config::{
    DaemonTuning, Paths, installed_browsers, is_brave_browser, pick_browser,
};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::{
    AccountSnapshot, ConsentDecision, EngineSnapshot, EngineStatus, EqConfig, StartConfig,
};
use swampbox_core::{
    ACCOUNT_CHOOSER_URL, APP_URL, LOGOUT_URL, PROFILE_DIR_NAME, SIGNIN_URL, VERSION,
};
use tokio::net::unix::pipe::{Receiver as PipeReceiver, Sender as PipeSender};
use tokio::process::{Child, Command};
use tokio::sync::{Mutex, Notify, broadcast};
use tracing::{debug, info, warn};

use crate::art::ArtCache;
use crate::cdp::{CdpClient, CdpEvent};
use crate::hypr::Hypr;

const AGENT_PARSE_JS: &str = include_str!("../../../agent/parse.js");
const AGENT_INNERTUBE_JS: &str = include_str!("../../../agent/innertube.js");
const AGENT_EQ_JS: &str = include_str!("../../../agent/eq.js");
const AGENT_PLAYER_JS: &str = include_str!("../../../agent/player.js");
const AGENT_BOOTSTRAP_JS: &str = include_str!("../../../agent/bootstrap.js");

const ENGINE_BASE_ARGS: &[&str] = &[
    "--no-first-run",
    "--no-default-browser-check",
    "--disable-extensions",
    "--disable-sync",
    "--disable-background-networking",
    "--disable-component-update",
    "--disable-default-apps",
    "--disable-gpu",
    "--disable-gpu-compositing",
    "--disable-notifications",
    "--disable-speech-api",
    "--disable-print-preview",
    "--renderer-process-limit=1",
    "--process-per-site",
    "--disk-cache-size=16777216",
    "--media-cache-size=16777216",
    "--js-flags=--max-old-space-size=96",
    "--disable-features=MediaRouter,Translate,OptimizationHints,InterestFeedContentSuggestions,AutofillServerCommunication,CertificateTransparencyComponentUpdater,BackForwardCache,SpareRendererForSitePerProcess,AudioServiceOutOfProcess,ProcessPerSiteUpToMainFrameThreshold",
    "--autoplay-policy=no-user-gesture-required",
];

/// Build the single injected page agent bundle from the modular ES2022+ sources.
pub fn build_agent_bundle() -> String {
    let mut bundle = String::with_capacity(
        AGENT_PARSE_JS.len()
            + AGENT_INNERTUBE_JS.len()
            + AGENT_EQ_JS.len()
            + AGENT_PLAYER_JS.len()
            + AGENT_BOOTSTRAP_JS.len()
            + 512,
    );
    bundle.push_str("(function() {\n\"use strict\";\n");
    for part in [
        AGENT_PARSE_JS,
        AGENT_INNERTUBE_JS,
        AGENT_EQ_JS,
        AGENT_PLAYER_JS,
        AGENT_BOOTSTRAP_JS,
    ] {
        bundle.push_str(&strip_esm_syntax(part));
        bundle.push('\n');
    }
    bundle.push_str("})();\n");
    bundle.replace("%%SWAMPBOX_VERSION%%", VERSION)
}

/// Strip top-level ES module `import ...` (including multi-line imports) and `export ` keywords
/// so the exact same files run natively in `node --test` as ESM AND inside Chromium's IIFE.
fn strip_esm_syntax(src: &str) -> String {
    let mut out = String::with_capacity(src.len());
    let mut in_import = false;
    for line in src.lines() {
        let trimmed = line.trim_start();
        if in_import {
            if trimmed.contains("from ") && trimmed.ends_with(';') {
                in_import = false;
            }
            continue;
        }
        if trimmed.starts_with("import ") {
            if !trimmed.ends_with(';') {
                in_import = true;
            }
            continue;
        }
        if trimmed.starts_with("export {") {
            continue;
        }
        if let Some(rest) = trimmed.strip_prefix("export default ") {
            out.push_str(rest);
        } else if let Some(rest) = trimmed.strip_prefix("export ") {
            out.push_str(rest);
        } else {
            out.push_str(line);
        }
        out.push('\n');
    }
    out
}

#[derive(Debug, Clone)]
pub struct BroadcastMsg {
    pub event: String,
    pub data: Value,
}

#[derive(Debug)]
struct EngineRuntime {
    child: Option<Child>,
    pid: u32,
    browser_path: Option<PathBuf>,
    cdp: Option<CdpClient>,
    session_id: Option<String>,
    target_id: Option<String>,
    status: EngineStatus,
    error: String,
    visible: bool,
    launched_at: Option<Instant>,
    page_since: Option<Instant>,
    last_activity: Instant,
    heap_mb: f64,
    renderer_mb: f64,
    browser_version: String,
    player_state: Value,
    account_state: AccountSnapshot,
    queue_state: Value,
    eq_config: EqConfig,
    start_config: StartConfig,
    agent_ready: bool,
    brave_ad_block: bool,
}

impl Default for EngineRuntime {
    fn default() -> Self {
        Self {
            child: None,
            pid: 0,
            browser_path: None,
            cdp: None,
            session_id: None,
            target_id: None,
            status: EngineStatus::Stopped,
            error: String::new(),
            visible: false,
            launched_at: None,
            page_since: None,
            last_activity: Instant::now(),
            heap_mb: 0.0,
            renderer_mb: 0.0,
            browser_version: String::new(),
            player_state: Value::Null,
            account_state: AccountSnapshot::default(),
            queue_state: Value::Null,
            eq_config: EqConfig::default(),
            start_config: StartConfig::default(),
            agent_ready: false,
            brave_ad_block: false,
        }
    }
}

#[derive(Debug, Clone)]
pub struct EngineController {
    paths: Paths,
    tuning: DaemonTuning,
    hypr: Hypr,
    art: ArtCache,
    events_tx: broadcast::Sender<BroadcastMsg>,
    rt: Arc<Mutex<EngineRuntime>>,
    ready_notify: Arc<Notify>,
    agent_bundle: Arc<String>,
}

impl EngineController {
    pub fn new(
        paths: Paths,
        tuning: DaemonTuning,
        hypr: Hypr,
        art: ArtCache,
        events_tx: broadcast::Sender<BroadcastMsg>,
    ) -> Self {
        Self {
            paths,
            tuning,
            hypr,
            art,
            events_tx,
            rt: Arc::new(Mutex::new(EngineRuntime::default())),
            ready_notify: Arc::new(Notify::new()),
            agent_bundle: Arc::new(build_agent_bundle()),
        }
    }

    pub fn art_cache(&self) -> &ArtCache {
        &self.art
    }

    pub fn hypr(&self) -> &Hypr {
        &self.hypr
    }

    pub fn paths(&self) -> &Paths {
        &self.paths
    }

    pub async fn describe_engine(&self) -> EngineSnapshot {
        let rt = self.rt.lock().await;
        EngineSnapshot {
            status: rt.status,
            error: rt.error.clone(),
            pid: rt.pid,
            browser: rt
                .browser_path
                .as_ref()
                .map_or_default(|p| p.display().to_string()),
            version: rt.browser_version.clone(),
            heap_mb: rt.heap_mb,
            renderer_mb: rt.renderer_mb,
            visible: rt.visible,
            art_base_url: self.art.base_url().to_string(),
            browsers: installed_browsers(),
        }
    }

    pub async fn hello_payload(&self) -> Value {
        let engine = self.describe_engine().await;
        let rt = self.rt.lock().await;
        let mut account = serde_json::to_value(&rt.account_state).unwrap_or(Value::Null);
        self.art.rewrite_json(&mut account);
        let mut player = rt.player_state.clone();
        self.art.rewrite_json(&mut player);
        let mut queue = rt.queue_state.clone();
        self.art.rewrite_json(&mut queue);

        json!({
            "version": VERSION,
            "pluginId": swampbox_core::PLUGIN_ID,
            "artBaseUrl": self.art.base_url(),
            "engine": engine,
            "account": account,
            "player": player,
            "queue": queue,
            "eq": rt.eq_config,
        })
    }

    pub async fn current_pid(&self) -> u32 {
        self.rt.lock().await.pid
    }

    pub async fn set_start_config(&self, cfg: StartConfig) {
        let mut rt = self.rt.lock().await;
        rt.start_config = cfg;
    }

    pub async fn start(
        &self,
        browser_override: Option<String>,
        brave_ad_block: Option<bool>,
    ) -> Result<EngineSnapshot> {
        {
            let rt = self.rt.lock().await;
            if rt.child.is_some()
                && matches!(
                    rt.status,
                    EngineStatus::Starting
                        | EngineStatus::Ready
                        | EngineStatus::Signin
                        | EngineStatus::Consent
                )
            {
                return Ok(self.describe_engine_locked(&rt));
            }
        }

        self.paths.ensure_dirs()?;
        if let Err(e) = self.paths.maybe_migrate_legacy_profile() {
            warn!("legacy profile migration skipped: {e}");
        }

        let configured_browser = {
            let rt = self.rt.lock().await;
            browser_override.or_else(|| {
                (!rt.start_config.browser.is_empty()).then(|| rt.start_config.browser.clone())
            })
        };

        let browser = pick_browser(configured_browser.as_deref()).ok_or_else(|| {
            SwampboxError::new(
                ErrorCode::BrowserMissing,
                "no Chromium-family browser found",
            )
        })?;

        let enable_brave_adblock = {
            let rt = self.rt.lock().await;
            brave_ad_block.unwrap_or(rt.start_config.brave_ad_block)
        };

        // Ensure Hyprland silent-workspace rules exist BEFORE spawning Chromium.
        self.hypr.register_rules().await;

        let (child, cdp, cdp_events) =
            spawn_chromium_with_cdp(&browser, &self.paths.profile_dir, enable_brave_adblock)?;
        let pid = child.id().unwrap_or(0);
        info!(
            "launched Chromium engine pid={pid} browser={}",
            browser.display()
        );

        {
            let mut rt = self.rt.lock().await;
            rt.child = Some(child);
            rt.pid = pid;
            rt.browser_path = Some(browser);
            rt.cdp = Some(cdp.clone());
            rt.session_id = None;
            rt.target_id = None;
            rt.status = EngineStatus::Starting;
            rt.error.clear();
            rt.visible = false;
            let now = Instant::now();
            rt.launched_at = Some(now);
            rt.page_since = Some(now);
            rt.last_activity = now;
            rt.agent_ready = false;
            rt.brave_ad_block = enable_brave_adblock;
        }
        self.broadcast_engine().await;

        // Spawn CDP event pump + attach to the YouTube Music page.
        self.spawn_cdp_event_loop(cdp_events);
        self.attach_and_inject(cdp).await?;

        Ok(self.describe_engine().await)
    }

    pub async fn stop(&self) -> Result<()> {
        let mut child_opt = {
            let mut rt = self.rt.lock().await;
            rt.cdp = None;
            rt.session_id = None;
            rt.target_id = None;
            rt.pid = 0;
            rt.status = EngineStatus::Stopped;
            rt.error.clear();
            rt.visible = false;
            rt.agent_ready = false;
            rt.heap_mb = 0.0;
            rt.renderer_mb = 0.0;
            if let Some(obj) = rt.player_state.as_object_mut() {
                obj.insert("playing".into(), json!(false));
                obj.insert("buffering".into(), json!(false));
                if obj
                    .get("videoId")
                    .and_then(Value::as_str)
                    .is_some_and(|v| !v.is_empty())
                {
                    obj.insert("state".into(), json!("paused"));
                }
            }
            rt.child.take()
        };
        self.ready_notify.notify_waiters();

        if let Some(ref mut child) = child_opt {
            if let Some(pid) = child.id() {
                #[allow(unsafe_code)]
                // SAFETY: sending SIGTERM to our own spawned child process.
                unsafe {
                    libc::kill(pid as libc::pid_t, libc::SIGTERM);
                }
            }
            if tokio::time::timeout(Duration::from_secs(3), child.wait())
                .await
                .is_err()
            {
                let _ = child.kill().await;
                let _ = child.wait().await;
            }
        }

        self.broadcast_engine().await;
        Ok(())
    }

    pub async fn restart(
        &self,
        browser_override: Option<String>,
        brave_ad_block: Option<bool>,
    ) -> Result<EngineSnapshot> {
        self.stop().await?;
        self.start(browser_override, brave_ad_block).await
    }

    pub async fn erase_profile(&self) -> Result<()> {
        self.stop().await?;
        if self.paths.profile_dir.exists() {
            tokio::fs::remove_dir_all(&self.paths.profile_dir).await?;
        }
        Ok(())
    }

    pub async fn engine_version(&self) -> Result<Value> {
        let cdp = {
            let rt = self.rt.lock().await;
            rt.cdp.clone()
        }
        .ok_or_else(|| SwampboxError::new(ErrorCode::EngineStopped, "engine stopped"))?;

        let info = cdp.send("Browser.getVersion", json!({}), None, 5).await?;
        if let Some(prod) = info.get("product").and_then(Value::as_str) {
            self.rt.lock().await.browser_version = prod.to_string();
        }
        Ok(info)
    }

    pub async fn show_window(&self) -> Result<()> {
        let pid = self.current_pid().await;
        if pid == 0 {
            return Err(SwampboxError::new(
                ErrorCode::EngineStopped,
                "engine stopped",
            ));
        }
        self.rt.lock().await.visible = true;
        self.hypr.show_window(pid).await;
        self.broadcast_engine().await;
        Ok(())
    }

    pub async fn hide_window(&self) -> Result<()> {
        let pid = self.current_pid().await;
        self.rt.lock().await.visible = false;
        self.hypr.hide_window(pid).await;
        self.broadcast_engine().await;
        Ok(())
    }

    pub async fn navigate_and_show(&self, url: &str, status: EngineStatus) -> Result<()> {
        if self.current_pid().await == 0 {
            self.start(None, None).await?;
        }
        let (cdp, sid) = self.require_session().await?;
        cdp.send("Page.navigate", json!({ "url": url }), Some(&sid), 10)
            .await?;
        {
            let mut rt = self.rt.lock().await;
            rt.status = status;
        }
        self.show_window().await
    }

    pub async fn begin_signin(&self) -> Result<()> {
        self.navigate_and_show(SIGNIN_URL, EngineStatus::Signin)
            .await
    }

    pub async fn switch_brand_account(&self) -> Result<()> {
        self.navigate_and_show(ACCOUNT_CHOOSER_URL, EngineStatus::Signin)
            .await
    }

    pub async fn signout(&self) -> Result<()> {
        if self.current_pid().await == 0 {
            return Ok(());
        }
        let (cdp, sid) = self.require_session().await?;
        cdp.send(
            "Page.navigate",
            json!({ "url": LOGOUT_URL }),
            Some(&sid),
            10,
        )
        .await?;
        Ok(())
    }

    pub async fn answer_consent(&self, decision: ConsentDecision) -> Result<()> {
        let (cdp, sid) = self.require_session().await?;
        let accept = matches!(decision, ConsentDecision::Accept);
        let expr = format!(
            "(() => {{ \
               const btns = Array.from(document.querySelectorAll('button, [role=button]')); \
               const pat = {}; \
               const hit = btns.find(b => pat.test((b.innerText || b.getAttribute('aria-label') || '').toLowerCase())); \
               if (hit) {{ hit.click(); return true; }} \
               return false; \
             }})()",
            if accept {
                "/accept|agree|allow|got it/"
            } else {
                "/reject|decline|essential/"
            }
        );
        let _ = cdp
            .send(
                "Runtime.evaluate",
                json!({ "expression": expr, "returnByValue": true }),
                Some(&sid),
                8,
            )
            .await?;
        Ok(())
    }

    /// Ensure the Chromium engine is running and the page agent is ready, waking it from
    /// idle sleep automatically when needed.
    async fn ensure_ready(&self) -> Result<()> {
        let needs_start = {
            let mut rt = self.rt.lock().await;
            rt.last_activity = Instant::now();
            if rt.agent_ready && rt.status == EngineStatus::Ready {
                return Ok(());
            }
            rt.child.is_none() || matches!(rt.status, EngineStatus::Stopped | EngineStatus::Error)
        };

        if needs_start {
            info!("auto-waking sleeping Chromium engine on user request");
            self.start(None, None).await?;
        }

        let deadline = Instant::now() + Duration::from_secs(15);
        loop {
            let notified = self.ready_notify.notified();
            {
                let rt = self.rt.lock().await;
                if rt.agent_ready && rt.status == EngineStatus::Ready {
                    return Ok(());
                }
                if matches!(
                    rt.status,
                    EngineStatus::Stopped
                        | EngineStatus::Error
                        | EngineStatus::Signin
                        | EngineStatus::Consent
                ) {
                    return Err(SwampboxError::new(
                        ErrorCode::EngineNotReady,
                        "engine did not become ready",
                    ));
                }
            }
            let Some(remaining) = deadline.checked_duration_since(Instant::now()) else {
                return Err(SwampboxError::new(
                    ErrorCode::Timeout,
                    "timed out waiting for Chromium engine to wake",
                ));
            };
            if tokio::time::timeout(remaining, notified).await.is_err() {
                return Err(SwampboxError::new(
                    ErrorCode::Timeout,
                    "timed out waiting for Chromium engine to wake",
                ));
            }
        }
    }

    /// Invoke an operation on the embedded page agent inside YouTube Music.
    pub async fn page_call(
        &self,
        op: &str,
        args: &Value,
        timeout_secs: u64,
        eq_update: Option<EqConfig>,
    ) -> Result<Value> {
        if let Some(eq) = eq_update {
            self.rt.lock().await.eq_config = eq;
        }

        // Background metadata/EQ syncs should not wake a sleeping engine.
        if matches!(op, "eq.set" | "account.info") {
            let ready = self.rt.lock().await.agent_ready;
            if !ready {
                return Ok(json!({ "deferred": true }));
            }
        } else {
            self.ensure_ready().await?;
        }

        self.rt.lock().await.last_activity = Instant::now();
        let (cdp, sid) = self.require_session().await?;
        let op_json = serde_json::to_string(op)?;
        let args_json = serde_json::to_string(args)?;
        let expr = format!(
            "(async () => {{ \
               if (!window.__swampboxAgent || typeof window.__swampboxAgent.call !== 'function') {{ \
                 return {{ __swampboxErr: 'engine-not-ready', message: 'page agent not initialized' }}; \
               }} \
               try {{ \
                 const data = await window.__swampboxAgent.call({op_json}, {args_json}); \
                 return {{ __swampboxOk: true, data }}; \
               }} catch (err) {{ \
                 return {{ __swampboxErr: (err && err.code) || 'page-error', message: String((err && err.message) || err || 'page error') }}; \
               }} \
             }})()"
        );

        let reply = cdp
            .send(
                "Runtime.evaluate",
                json!({
                    "expression": expr,
                    "awaitPromise": true,
                    "returnByValue": true,
                }),
                Some(&sid),
                timeout_secs,
            )
            .await?;

        if let Some(exc) = reply.get("exceptionDetails") {
            let msg = exc
                .get("text")
                .and_then(Value::as_str)
                .unwrap_or("JS exception");
            return Err(SwampboxError::new(ErrorCode::PageError, msg));
        }

        let val = reply
            .get("result")
            .and_then(|r| r.get("value"))
            .cloned()
            .unwrap_or(Value::Null);

        if let Some(err_code) = val.get("__swampboxErr").and_then(Value::as_str) {
            let msg = val
                .get("message")
                .and_then(Value::as_str)
                .unwrap_or(err_code);
            let mapped = match err_code {
                "not-signed-in" => ErrorCode::NotSignedIn,
                "engine-not-ready" => ErrorCode::EngineNotReady,
                "bad-args" => ErrorCode::BadArgs,
                _ => ErrorCode::PageError,
            };
            return Err(SwampboxError::new(mapped, msg));
        }

        let mut data = val.get("data").cloned().unwrap_or(Value::Null);
        self.art.rewrite_json(&mut data);
        Ok(data)
    }

    /// Spawn a background supervisor that checks child health and heap/age recycling.
    pub fn spawn_watchdog(&self) -> tokio::task::JoinHandle<()> {
        let ctrl = self.clone();
        tokio::spawn(async move {
            let mut interval = tokio::time::interval(Duration::from_secs(15));
            loop {
                interval.tick().await;
                let exited = {
                    let mut rt = ctrl.rt.lock().await;
                    if let Some(ref mut child) = rt.child {
                        matches!(child.try_wait(), Ok(Some(_)))
                    } else {
                        false
                    }
                };
                if exited {
                    warn!("Chromium engine exited unexpectedly; marking stopped");
                    let _ = ctrl.stop().await;
                    continue;
                }

                // Update JS heap stats if ready, and sleep Chromium when idle+paused.
                let session_opt = {
                    let mut rt = ctrl.rt.lock().await;
                    let is_playing = rt
                        .player_state
                        .get("playing")
                        .and_then(Value::as_bool)
                        .unwrap_or(false)
                        || rt
                            .player_state
                            .get("state")
                            .and_then(Value::as_str)
                            .is_some_and(|s| s == "playing");
                    if is_playing || rt.visible {
                        rt.last_activity = Instant::now();
                    }

                    let idle_mins = rt
                        .start_config
                        .idle_stop_minutes
                        .unwrap_or(ctrl.tuning.idle_stop_minutes);
                    let idle_exceeded = idle_mins > 0
                        && rt.status == EngineStatus::Ready
                        && !rt.visible
                        && !is_playing
                        && rt.last_activity.elapsed() >= Duration::from_secs(idle_mins * 60);
                    if idle_exceeded {
                        info!(
                            "Chromium engine idle for {idle_mins}m while paused — sleeping to free RAM"
                        );
                        drop(rt);
                        let _ = ctrl.stop().await;
                        continue;
                    }

                    if rt.status == EngineStatus::Ready {
                        rt.cdp.clone().zip(rt.session_id.clone())
                    } else {
                        None
                    }
                };
                if let Some((cdp, sid)) = session_opt
                    && let Ok(val) = cdp
                        .send("Runtime.getHeapUsage", json!({}), Some(&sid), 5)
                        .await
                    && let Some(used) = val.get("usedSize").and_then(Value::as_f64)
                {
                    let heap_mb = (used / (1024.0 * 1024.0) * 10.0).round() / 10.0;
                    let mut rt = ctrl.rt.lock().await;
                    rt.heap_mb = heap_mb;
                    let max_heap =
                        rt.start_config
                            .recycle_heap_mb
                            .unwrap_or(ctrl.tuning.recycle_heap_mb) as f64;
                    let max_hours = rt
                        .start_config
                        .recycle_hours
                        .unwrap_or(ctrl.tuning.recycle_hours);
                    let age_exceeded = rt
                        .page_since
                        .is_some_and(|t| t.elapsed() >= Duration::from_secs(max_hours * 3600));
                    let is_paused = rt
                        .player_state
                        .get("state")
                        .and_then(Value::as_str)
                        .is_some_and(|s| s != "playing");
                    if is_paused && (heap_mb > max_heap || age_exceeded) {
                        info!("recycling idle YouTube Music page (heap={heap_mb}MB)");
                        rt.page_since = Some(Instant::now());
                        drop(rt);
                        let _ = cdp.send("Page.reload", json!({}), Some(&sid), 10).await;
                    }
                }
            }
        })
    }

    async fn require_session(&self) -> Result<(CdpClient, String)> {
        let rt = self.rt.lock().await;
        let cdp = rt
            .cdp
            .clone()
            .ok_or_else(|| SwampboxError::new(ErrorCode::EngineStopped, "engine stopped"))?;
        let sid = rt.session_id.clone().ok_or_else(|| {
            SwampboxError::new(ErrorCode::EngineNotReady, "CDP page session not attached")
        })?;
        Ok((cdp, sid))
    }

    async fn attach_and_inject(&self, cdp: CdpClient) -> Result<()> {
        if let Ok(ver) = cdp.send("Browser.getVersion", json!({}), None, 5).await
            && let Some(prod) = ver.get("product").and_then(Value::as_str)
        {
            self.rt.lock().await.browser_version = prod.to_string();
        }

        // Wait briefly for the page target to appear.
        let mut target_id = None;
        for _ in 0..40 {
            let res = cdp.send("Target.getTargets", json!({}), None, 5).await?;
            if let Some(infos) = res.get("targetInfos").and_then(Value::as_array) {
                for info in infos {
                    if info.get("type").and_then(Value::as_str) == Some("page")
                        && let Some(tid) = info.get("targetId").and_then(Value::as_str)
                    {
                        target_id = Some(tid.to_string());
                        break;
                    }
                }
            }
            if target_id.is_some() {
                break;
            }
            tokio::time::sleep(Duration::from_millis(150)).await;
        }

        let target_id = target_id.ok_or_else(|| {
            SwampboxError::new(ErrorCode::CdpError, "Chromium opened with no page target")
        })?;

        let attached = cdp
            .send(
                "Target.attachToTarget",
                json!({ "targetId": target_id, "flatten": true }),
                None,
                5,
            )
            .await?;

        let session_id = attached
            .get("sessionId")
            .and_then(Value::as_str)
            .ok_or_else(|| SwampboxError::new(ErrorCode::CdpError, "missing sessionId"))?
            .to_string();

        {
            let mut rt = self.rt.lock().await;
            rt.target_id = Some(target_id);
            rt.session_id = Some(session_id.clone());
        }

        let _ = cdp
            .send("Page.enable", json!({}), Some(&session_id), 5)
            .await;
        // Block redundant YouTube Music album-art & thumbnail downloads inside the hidden
        // renderer (Swampbox's Rust art cache fetches artwork directly for QML) while leaving
        // Google sign-in images/CAPTCHAs untouched.
        let _ = cdp
            .send("Network.enable", json!({}), Some(&session_id), 5)
            .await;
        let _ = cdp
            .send(
                "Network.setBlockedURLs",
                json!({
                    "urls": [
                        "*://lh3.googleusercontent.com/*",
                        "*://yt3.ggpht.com/*",
                        "*://yt3.googleusercontent.com/*",
                        "*://i.ytimg.com/*"
                    ]
                }),
                Some(&session_id),
                5,
            )
            .await;
        let _ = cdp
            .send("Runtime.enable", json!({}), Some(&session_id), 5)
            .await;
        let _ = cdp
            .send(
                "Runtime.addBinding",
                json!({ "name": "swampboxPush" }),
                Some(&session_id),
                5,
            )
            .await;

        let bundle = self.agent_bundle.as_str();
        let _ = cdp
            .send(
                "Page.addScriptToEvaluateOnNewDocument",
                json!({ "source": bundle }),
                Some(&session_id),
                5,
            )
            .await;

        // Also inject into the already-loading document.
        let _ = cdp
            .send(
                "Runtime.evaluate",
                json!({ "expression": bundle }),
                Some(&session_id),
                8,
            )
            .await;

        Ok(())
    }

    fn spawn_cdp_event_loop(&self, mut rx: tokio::sync::mpsc::UnboundedReceiver<CdpEvent>) {
        let ctrl = self.clone();
        tokio::spawn(async move {
            while let Some(evt) = rx.recv().await {
                if evt.method == "Runtime.bindingCalled"
                    && evt.params.get("name").and_then(Value::as_str) == Some("swampboxPush")
                    && let Some(raw_payload) = evt.params.get("payload").and_then(Value::as_str)
                {
                    ctrl.handle_agent_push(raw_payload).await;
                } else if evt.method == "Page.frameNavigated"
                    && let Some(url) = evt
                        .params
                        .get("frame")
                        .and_then(|f| f.get("url"))
                        .and_then(Value::as_str)
                {
                    let is_top = evt
                        .params
                        .get("frame")
                        .and_then(|f| f.get("parentId"))
                        .is_none();
                    if is_top && url.starts_with(APP_URL) {
                        debug!("top frame navigated to YouTube Music");
                    }
                }
            }
        });
    }

    async fn handle_agent_push(&self, raw: &str) {
        let Ok(mut msg) = serde_json::from_str::<Value>(raw) else {
            warn!("invalid swampboxPush payload");
            return;
        };
        let Some(kind) = msg.get("type").and_then(Value::as_str).map(String::from) else {
            return;
        };
        let mut data = msg.get_mut("data").map_or(Value::Null, Value::take);
        self.art.rewrite_json(&mut data);

        match kind.as_str() {
            "hello" | "ready" => {
                let was_signin = {
                    let mut rt = self.rt.lock().await;
                    let prev = rt.status;
                    rt.agent_ready = true;
                    rt.status = EngineStatus::Ready;
                    rt.last_activity = Instant::now();
                    rt.error.clear();
                    if let Some(acc_val) = data.get("account")
                        && let Ok(acc) = serde_json::from_value::<AccountSnapshot>(acc_val.clone())
                    {
                        rt.account_state = acc;
                    }
                    prev == EngineStatus::Signin
                };
                self.ready_notify.notify_waiters();
                if was_signin {
                    let _ = self.hide_window().await;
                } else {
                    self.broadcast_engine().await;
                }
                if let Some(acc_val) = data.get("account") {
                    let _ = self.events_tx.send(BroadcastMsg {
                        event: "account".into(),
                        data: acc_val.clone(),
                    });
                }
                // Re-apply EQ & startup settings after page agent boots.
                let (eq, start_cfg) = {
                    let rt = self.rt.lock().await;
                    (rt.eq_config.clone(), rt.start_config.clone())
                };
                if (eq.enabled || eq.loudness)
                    && let Ok(args) = serde_json::to_value(&eq)
                {
                    let _ = self.page_call("eq.set", &args, 5, None).await;
                }
                if let Some(vol) = start_cfg.start_volume.as_percent() {
                    let _ = self
                        .page_call("volume", &json!({ "level": vol }), 5, None)
                        .await;
                }
            }
            "player" => {
                {
                    let mut rt = self.rt.lock().await;
                    if data
                        .get("playing")
                        .and_then(Value::as_bool)
                        .unwrap_or(false)
                    {
                        rt.last_activity = Instant::now();
                    }
                    rt.player_state = data.clone();
                }
                let _ = self.events_tx.send(BroadcastMsg {
                    event: "player".into(),
                    data,
                });
            }
            "account" => {
                if let Ok(acc) = serde_json::from_value::<AccountSnapshot>(data.clone()) {
                    self.rt.lock().await.account_state = acc;
                }
                let _ = self.events_tx.send(BroadcastMsg {
                    event: "account".into(),
                    data,
                });
            }
            "queue" => {
                self.rt.lock().await.queue_state = data.clone();
                let _ = self.events_tx.send(BroadcastMsg {
                    event: "queue".into(),
                    data,
                });
            }
            "consent" => {
                self.rt.lock().await.status = EngineStatus::Consent;
                self.broadcast_engine().await;
            }
            "signin" => {
                self.rt.lock().await.status = EngineStatus::Signin;
                self.broadcast_engine().await;
            }
            other => {
                debug!("forwarding custom agent event: {other}");
                let _ = self.events_tx.send(BroadcastMsg {
                    event: other.into(),
                    data,
                });
            }
        }
    }

    async fn broadcast_engine(&self) {
        let snap = self.describe_engine().await;
        if let Ok(data) = serde_json::to_value(snap) {
            let _ = self.events_tx.send(BroadcastMsg {
                event: "engine".into(),
                data,
            });
        }
    }

    fn describe_engine_locked(&self, rt: &EngineRuntime) -> EngineSnapshot {
        EngineSnapshot {
            status: rt.status,
            error: rt.error.clone(),
            pid: rt.pid,
            browser: rt
                .browser_path
                .as_ref()
                .map_or_default(|p| p.display().to_string()),
            version: rt.browser_version.clone(),
            heap_mb: rt.heap_mb,
            renderer_mb: rt.renderer_mb,
            visible: rt.visible,
            art_base_url: self.art.base_url().to_string(),
            browsers: installed_browsers(),
        }
    }
}

/// Resolve `/usr/bin/chromium` directly to `/usr/lib/chromium/chromium` when available so
/// Omarchy/Arch desktop wrapper flags (video-accel features and desktop extensions) do not
/// leak into Swampbox's audio-only engine.
fn resolve_direct_browser(browser: &Path) -> (PathBuf, bool) {
    if browser == Path::new("/usr/bin/chromium") {
        let direct = Path::new("/usr/lib/chromium/chromium");
        if direct.is_file() {
            return (direct.to_path_buf(), true);
        }
    }
    (browser.to_path_buf(), false)
}

/// Spawn Chromium with `--remote-debugging-pipe` wired to fds 3 (read by browser) & 4 (written by browser).
fn spawn_chromium_with_cdp(
    browser: &Path,
    profile_dir: &Path,
    brave_ad_block: bool,
) -> Result<(
    Child,
    CdpClient,
    tokio::sync::mpsc::UnboundedReceiver<CdpEvent>,
)> {
    let (to_browser_r, to_browser_w) = create_pipe()?;
    let (from_browser_r, from_browser_w) = create_pipe()?;

    set_nonblocking(to_browser_w.as_raw_fd())?;
    set_nonblocking(from_browser_r.as_raw_fd())?;

    let (exec_bin, bypassed_wrapper) = resolve_direct_browser(browser);
    let mut cmd = Command::new(&exec_bin);
    if bypassed_wrapper {
        // Keep the same secret store & Wayland backend as desktop Chromium so existing Google
        // cookies decrypt cleanly and Hyprland's silent-workspace rule matches normally.
        cmd.arg("--password-store=gnome-libsecret")
            .arg("--ozone-platform=wayland")
            .arg("--ozone-platform-hint=wayland");
    }
    cmd.arg(format!("--user-data-dir={}", profile_dir.display()))
        .arg(format!("--profile-directory={PROFILE_DIR_NAME}"));

    for arg in ENGINE_BASE_ARGS {
        if *arg == "--disable-component-update" && brave_ad_block && is_brave_browser(browser) {
            continue;
        }
        cmd.arg(arg);
    }

    cmd.arg("--remote-debugging-pipe")
        .arg(format!("--app={APP_URL}"))
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .kill_on_drop(false);

    let child_read_fd = to_browser_r.as_raw_fd();
    let child_write_fd = from_browser_w.as_raw_fd();

    #[allow(unsafe_code)]
    // SAFETY: pre_exec runs in the forked child before execve. We only call async-signal-safe
    // libc syscalls (`dup2`, `fcntl`, `close`) to map the two pipe ends onto fds 3 and 4
    // expected by Chromium's `--remote-debugging-pipe`.
    unsafe {
        cmd.pre_exec(move || {
            // Move out of 3/4 first if they happen to collide.
            let mut r_fd = child_read_fd;
            let mut w_fd = child_write_fd;
            if r_fd == 4 {
                let tmp = libc::fcntl(r_fd, libc::F_DUPFD_CLOEXEC, 5);
                if tmp < 0 {
                    return Err(std::io::Error::last_os_error());
                }
                r_fd = tmp;
            }
            if w_fd == 3 {
                let tmp = libc::fcntl(w_fd, libc::F_DUPFD_CLOEXEC, 5);
                if tmp < 0 {
                    return Err(std::io::Error::last_os_error());
                }
                w_fd = tmp;
            }
            if libc::dup2(r_fd, 3) < 0 {
                return Err(std::io::Error::last_os_error());
            }
            if libc::dup2(w_fd, 4) < 0 {
                return Err(std::io::Error::last_os_error());
            }
            // Clear FD_CLOEXEC on 3 and 4 so Chromium inherits them across exec.
            libc::fcntl(3, libc::F_SETFD, 0);
            libc::fcntl(4, libc::F_SETFD, 0);
            Ok(())
        });
    }

    let child = cmd.spawn()?;
    // Close child-side ends in parent immediately.
    drop(to_browser_r);
    drop(from_browser_w);

    let sender = PipeSender::from_owned_fd(to_browser_w)?;
    let receiver = PipeReceiver::from_owned_fd(from_browser_r)?;
    let (cdp, events) = CdpClient::from_streams(receiver, sender);

    Ok((child, cdp, events))
}

fn create_pipe() -> std::io::Result<(OwnedFd, OwnedFd)> {
    let mut fds = [0 as libc::c_int; 2];
    #[allow(unsafe_code)]
    // SAFETY: valid 2-element fd array passed to pipe2 with O_CLOEXEC.
    let rc = unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC) };
    if rc != 0 {
        return Err(std::io::Error::last_os_error());
    }
    #[allow(unsafe_code)]
    // SAFETY: fds[0] and fds[1] are newly created, exclusively owned file descriptors.
    unsafe {
        Ok((OwnedFd::from_raw_fd(fds[0]), OwnedFd::from_raw_fd(fds[1])))
    }
}

fn set_nonblocking(fd: libc::c_int) -> std::io::Result<()> {
    #[allow(unsafe_code)]
    // SAFETY: fcntl F_GETFL/F_SETFL on an open owned pipe fd.
    unsafe {
        let flags = libc::fcntl(fd, libc::F_GETFL);
        if flags < 0 {
            return Err(std::io::Error::last_os_error());
        }
        if libc::fcntl(fd, libc::F_SETFL, flags | libc::O_NONBLOCK) < 0 {
            return Err(std::io::Error::last_os_error());
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn strip_esm_syntax_removes_imports_and_exports_cleanly() {
        let src = "import {\n  foo,\n  bar,\n} from './bar.js';\nexport function hello() { return 1; }\nexport const x = 2;\nexport { x };\n";
        let stripped = strip_esm_syntax(src);
        assert!(!stripped.contains("import "));
        assert!(!stripped.contains("export "));
        assert!(!stripped.contains("from './bar.js'"));
        assert!(stripped.contains("function hello()"));
        assert!(stripped.contains("const x = 2;"));
    }

    #[test]
    fn embedded_agent_bundle_has_no_esm_leaks_and_substitutes_version() {
        let bundle = build_agent_bundle();
        assert!(!bundle.contains("%%SWAMPBOX_VERSION%%"));
        assert!(bundle.contains(VERSION));
        for line in bundle.lines() {
            let trimmed = line.trim_start();
            assert!(!trimmed.starts_with("import "), "import leak: {line}");
            assert!(!trimmed.starts_with("export "), "export leak: {line}");
        }
    }
}
