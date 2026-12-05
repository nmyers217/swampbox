use std::env;
use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;

use serde_json::Value;
use tokio::io::{AsyncBufReadExt, BufReader};
use tokio::net::UnixStream;
use tokio::process::Command;
use tokio::time::timeout;
use tracing::{debug, warn};

const SPECIAL_NAME: &str = "swampbox";
const WINDOW_CLASS_RE: &str = "^(chrome|brave|vivaldi|msedge)-music\\.youtube\\.com__-Swampbox$";

/// Runtime Hyprland integration (Hyprland 0.56 Lua eval + dispatch + `.socket2.sock` reload guard).
/// Never edits user config files.
#[derive(Debug, Clone)]
pub struct Hypr {
    hyprctl: Option<PathBuf>,
    events_socket: Option<PathBuf>,
}

impl Hypr {
    pub fn from_env() -> Self {
        let hyprctl = env::var_os("SWAMPBOX_HYPRCTL")
            .map(PathBuf::from)
            .or_else(|| {
                let p = PathBuf::from("/usr/bin/hyprctl");
                p.is_file().then_some(p)
            });

        let events_socket = env::var_os("SWAMPBOX_HYPR_EVENTS")
            .map(PathBuf::from)
            .or_else(|| {
                let runtime = env::var_os("XDG_RUNTIME_DIR")?;
                let sig = env::var_os("HYPRLAND_INSTANCE_SIGNATURE")?;
                Some(
                    PathBuf::from(runtime)
                        .join("hypr")
                        .join(sig)
                        .join(".socket2.sock"),
                )
            });

        Self {
            hyprctl,
            events_socket,
        }
    }

    pub fn rule_lua() -> String {
        format!(
            "local R = _G.__swampbox_rules; \
             if R then for _, r in pairs(R) do pcall(function() r:set_enabled(false) end) end end; \
             _G.__swampbox_rules = {{ hl.window_rule({{ \
             match = {{ class = [[{WINDOW_CLASS_RE}]] }}, \
             workspace = [[special:{SPECIAL_NAME} silent]], \
             no_initial_focus = true, no_anim = true, focus_on_activate = false, \
             suppress_event = [[activate activatefocus]], \
             float = true, size = {{ 1100, 760 }}, center = true, \
             opacity = [[1.0 override 1.0 override]] }}) }}"
        )
    }

    pub fn sanitize_lua_word(v: &str) -> Option<&str> {
        let trimmed = v.trim();
        let valid = !trimmed.is_empty()
            && trimmed.len() <= 64
            && trimmed.bytes().all(|b| {
                b.is_ascii_alphanumeric() || matches!(b, b'_' | b'.' | b':' | b'@' | b'+' | b'-')
            });
        valid.then_some(trimmed)
    }

    async fn run_ctl(&self, args: &[&str]) -> String {
        let Some(bin) = &self.hyprctl else {
            return String::new();
        };
        let fut = Command::new(bin)
            .args(args)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .output();

        match timeout(Duration::from_secs(5), fut).await {
            Ok(Ok(out)) => String::from_utf8_lossy(&out.stdout).into_owned(),
            Ok(Err(e)) => {
                debug!("hyprctl {:?} failed: {e}", args.first());
                String::new()
            }
            Err(_) => {
                warn!("hyprctl {:?} timed out", args.first());
                String::new()
            }
        }
    }

    pub async fn register_rules(&self) {
        let lua = Self::rule_lua();
        let _ = self.run_ctl(&["eval", &lua]).await;
    }

    async fn dispatch(&self, lua: &str) {
        let reply = self.run_ctl(&["dispatch", lua]).await;
        let trimmed = reply.trim();
        if !trimmed.is_empty() && trimmed != "ok" {
            debug!("hyprctl dispatch reply: {trimmed}");
        }
    }

    async fn clients(&self) -> Vec<Value> {
        let raw = self.run_ctl(&["-j", "clients"]).await;
        serde_json::from_str(&raw).unwrap_or_default()
    }

    async fn find_engine_window(&self, engine_pid: u32) -> Option<Value> {
        for client in self.clients().await {
            let class = client.get("class").and_then(Value::as_str).unwrap_or("");
            let matches_class = class.ends_with("-music.youtube.com__-Swampbox")
                && (class.starts_with("chrome-")
                    || class.starts_with("brave-")
                    || class.starts_with("vivaldi-")
                    || class.starts_with("msedge-"));
            if !matches_class {
                continue;
            }
            let pid = client.get("pid").and_then(Value::as_u64).unwrap_or(0) as u32;
            if engine_pid == 0 || pid == engine_pid {
                return Some(client);
            }
        }
        None
    }

    async fn monitors_showing_special(&self) -> Vec<String> {
        let raw = self.run_ctl(&["-j", "monitors"]).await;
        let mons: Vec<Value> = serde_json::from_str(&raw).unwrap_or_default();
        let want = format!("special:{SPECIAL_NAME}");
        mons.into_iter()
            .filter_map(|m| {
                let sp = m
                    .get("specialWorkspace")
                    .and_then(|s| s.get("name"))
                    .and_then(Value::as_str)?;
                if sp == want {
                    m.get("name").and_then(Value::as_str).map(String::from)
                } else {
                    None
                }
            })
            .collect()
    }

    /// Show the hidden Chromium engine window (for Sign-In or Switch Brand Account).
    pub async fn show_window(&self, engine_pid: u32) {
        if self.monitors_showing_special().await.is_empty() {
            self.dispatch(&format!(
                "hl.dsp.workspace.toggle_special([[{SPECIAL_NAME}]])"
            ))
            .await;
        }
        if let Some(client) = self.find_engine_window(engine_pid).await
            && let Some(addr) = client
                .get("address")
                .and_then(Value::as_str)
                .and_then(Self::sanitize_lua_word)
        {
            self.dispatch(&format!("hl.dsp.focus({{ window = [[address:{addr}]] }})"))
                .await;
        }
    }

    /// Hide the Chromium engine window back into `special:swampbox`.
    pub async fn hide_window(&self, engine_pid: u32) {
        if let Some(client) = self.find_engine_window(engine_pid).await {
            let ws_name = client
                .get("workspace")
                .and_then(|w| w.get("name"))
                .and_then(Value::as_str)
                .unwrap_or("");
            let want = format!("special:{SPECIAL_NAME}");
            if ws_name != want
                && let Some(addr) = client
                    .get("address")
                    .and_then(Value::as_str)
                    .and_then(Self::sanitize_lua_word)
            {
                self.dispatch(&format!(
                    "hl.dsp.window.move({{ window = [[address:{addr}]], workspace = [[{want}]], follow = false }})"
                ))
                .await;
            }
        }

        for mon in self.monitors_showing_special().await {
            if let Some(safe_mon) = Self::sanitize_lua_word(&mon) {
                self.dispatch(&format!("hl.dsp.focus({{ monitor = [[{safe_mon}]] }})"))
                    .await;
                self.dispatch(&format!(
                    "hl.dsp.workspace.toggle_special([[{SPECIAL_NAME}]])"
                ))
                .await;
            }
        }
    }

    /// Background guard: re-registers Hyprland rules whenever `configreloaded` fires.
    pub fn spawn_reload_guard(&self) -> tokio::task::JoinHandle<()> {
        let hypr = self.clone();
        tokio::spawn(async move {
            let Some(sock_path) = hypr.events_socket.clone() else {
                return;
            };
            loop {
                match UnixStream::connect(&sock_path).await {
                    Ok(stream) => {
                        let mut lines = BufReader::new(stream).lines();
                        while let Ok(Some(line)) = lines.next_line().await {
                            if line.starts_with("configreloaded>>") {
                                debug!("Hyprland config reloaded — re-registering Swampbox rules");
                                hypr.register_rules().await;
                            }
                        }
                    }
                    Err(_) => {
                        tokio::time::sleep(Duration::from_secs(3)).await;
                    }
                }
            }
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lua_word_rejects_injection_attempts() {
        assert_eq!(Hypr::sanitize_lua_word("0x55a1bc20"), Some("0x55a1bc20"));
        assert_eq!(Hypr::sanitize_lua_word("HDMI-A-1"), Some("HDMI-A-1"));
        assert_eq!(Hypr::sanitize_lua_word("foo]] os.execute('id') [["), None);
        assert_eq!(Hypr::sanitize_lua_word("bad\nline"), None);
        assert_eq!(Hypr::sanitize_lua_word(""), None);
    }

    #[test]
    fn rule_lua_contains_expected_class_and_workspace() {
        let lua = Hypr::rule_lua();
        assert!(lua.contains("hl.window_rule"));
        assert!(lua.contains("special:swampbox silent"));
        assert!(lua.contains("focus_on_activate = false"));
    }
}
