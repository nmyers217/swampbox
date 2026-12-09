use std::env;
use std::fs;
use std::path::{Path, PathBuf};

use crate::PLUGIN_ID;

const BROWSER_CANDIDATES: &[&str] = &[
    "/usr/bin/chromium",
    "/usr/bin/google-chrome-stable",
    "/usr/bin/brave",
    "/usr/bin/brave-browser",
    "/usr/bin/vivaldi-stable",
    "/usr/bin/microsoft-edge-stable",
];

#[derive(Debug, Clone)]
pub struct Paths {
    pub data_dir: PathBuf,
    pub cache_dir: PathBuf,
    pub art_cache_dir: PathBuf,
    pub offline_cache_dir: PathBuf,
    pub state_dir: PathBuf,
    pub runtime_dir: PathBuf,
    pub profile_dir: PathBuf,
    pub socket_path: PathBuf,
    pub lock_path: PathBuf,
}

impl Paths {
    pub fn from_env() -> Self {
        let home = env::var_os("HOME").map_or_else(|| PathBuf::from("/tmp"), PathBuf::from);

        let xdg_data = env_path("XDG_DATA_HOME").unwrap_or_else(|| home.join(".local/share"));
        let xdg_cache = env_path("XDG_CACHE_HOME").unwrap_or_else(|| home.join(".cache"));
        let xdg_state = env_path("XDG_STATE_HOME").unwrap_or_else(|| home.join(".local/state"));
        let xdg_runtime = env_path("XDG_RUNTIME_DIR")
            .unwrap_or_else(|| PathBuf::from(format!("/tmp/swampbox-runtime-{}", current_uid())));

        let data_dir = xdg_data.join(PLUGIN_ID);
        let cache_dir = env_path("SWAMPBOX_CACHE_DIR").unwrap_or_else(|| xdg_cache.join(PLUGIN_ID));
        let art_cache_dir = cache_dir.join("art");
        let offline_cache_dir = cache_dir.join("offline");
        let state_dir = xdg_state.join(PLUGIN_ID);
        let runtime_dir =
            env_path("SWAMPBOX_RUNTIME_DIR").unwrap_or_else(|| xdg_runtime.join(PLUGIN_ID));
        let profile_dir =
            env_path("SWAMPBOX_PROFILE_DIR").unwrap_or_else(|| data_dir.join("engine"));
        let socket_path = runtime_dir.join("bridge.sock");
        let lock_path = runtime_dir.join("bridge.lock");

        Self {
            data_dir,
            cache_dir,
            art_cache_dir,
            offline_cache_dir,
            state_dir,
            runtime_dir,
            profile_dir,
            socket_path,
            lock_path,
        }
    }

    /// Ensure all required directories exist with restrictive permissions (`0700` for runtime/data).
    pub fn ensure_dirs(&self) -> std::io::Result<()> {
        for dir in [
            &self.data_dir,
            &self.cache_dir,
            &self.art_cache_dir,
            &self.offline_cache_dir,
            &self.state_dir,
            &self.runtime_dir,
        ] {
            create_dir_0700(dir)?;
        }
        Ok(())
    }
}

#[derive(Debug, Clone)]
pub struct DaemonTuning {
    pub idle_stop_minutes: u64,
    pub signin_max_seconds: u64,
    pub art_cache_max_bytes: u64,
    pub art_fetch_concurrency: usize,
    pub offline_cache_max_bytes: u64,
    pub offline_download_concurrency: usize,
}

impl DaemonTuning {
    pub fn from_env() -> Self {
        Self {
            idle_stop_minutes: env_u64("SWAMPBOX_IDLE_STOP_MIN", 10, 0, 1440),
            signin_max_seconds: env_u64("SWAMPBOX_SIGNIN_MAX", 600, 10, 3600),
            art_cache_max_bytes: env_u64("SWAMPBOX_ART_CACHE_MB", 150, 10, 2000) * 1024 * 1024,
            art_fetch_concurrency: env_u64("SWAMPBOX_ART_CONCURRENCY", 4, 1, 16) as usize,
            offline_cache_max_bytes: env_u64("SWAMPBOX_OFFLINE_CACHE_MB", 2048, 0, 102_400)
                * 1024
                * 1024,
            offline_download_concurrency: env_u64("SWAMPBOX_OFFLINE_CONCURRENCY", 2, 1, 6) as usize,
        }
    }
}

/// Pick the preferred browser executable: explicit configured path (if executable), else first available.
pub fn pick_browser(configured: Option<&str>) -> Option<PathBuf> {
    if let Some(custom) = configured.map(str::trim).filter(|s| !s.is_empty()) {
        let p = PathBuf::from(custom);
        if p.is_absolute() && is_executable(&p) {
            return Some(p);
        }
    }
    BROWSER_CANDIDATES
        .iter()
        .map(PathBuf::from)
        .find(|p| is_executable(p))
}

fn is_executable(path: &Path) -> bool {
    use std::os::unix::fs::PermissionsExt;
    fs::metadata(path).is_ok_and(|m| m.is_file() && (m.permissions().mode() & 0o111 != 0))
}

fn create_dir_0700(path: &Path) -> std::io::Result<()> {
    use std::os::unix::fs::PermissionsExt;
    fs::create_dir_all(path)?;
    fs::set_permissions(path, fs::Permissions::from_mode(0o700))?;
    Ok(())
}

fn env_path(key: &str) -> Option<PathBuf> {
    env::var_os(key)
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
}

fn env_u64(key: &str, default: u64, min: u64, max: u64) -> u64 {
    env::var(key)
        .ok()
        .and_then(|s| s.parse::<u64>().ok())
        .map_or(default, |v| v.clamp(min, max))
}

fn current_uid() -> u32 {
    fs::metadata("/proc/self").map_or(1000, |m| {
        use std::os::unix::fs::MetadataExt;
        m.uid()
    })
}
