use std::env;
use std::fs;
use std::path::{Path, PathBuf};

use crate::{LEGACY_PLUGIN_ID, PLUGIN_ID};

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
    pub legacy_data_dir: PathBuf,
    pub cache_dir: PathBuf,
    pub art_cache_dir: PathBuf,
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
        let legacy_data_dir = xdg_data.join(LEGACY_PLUGIN_ID);
        let cache_dir = env_path("SWAMPBOX_CACHE_DIR").unwrap_or_else(|| xdg_cache.join(PLUGIN_ID));
        let art_cache_dir = cache_dir.join("art");
        let state_dir = xdg_state.join(PLUGIN_ID);
        let runtime_dir =
            env_path("SWAMPBOX_RUNTIME_DIR").unwrap_or_else(|| xdg_runtime.join(PLUGIN_ID));
        let profile_dir =
            env_path("SWAMPBOX_PROFILE_DIR").unwrap_or_else(|| data_dir.join("engine"));
        let socket_path = runtime_dir.join("bridge.sock");
        let lock_path = runtime_dir.join("bridge.lock");

        Self {
            data_dir,
            legacy_data_dir,
            cache_dir,
            art_cache_dir,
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
            &self.state_dir,
            &self.runtime_dir,
        ] {
            create_dir_0700(dir)?;
        }
        Ok(())
    }

    /// One-time safe copy of v1's Chromium profile into `ogremagi.swampbox`'s isolated profile dir
    /// if the target profile does not exist yet. Never deletes or modifies v1's profile.
    pub fn maybe_migrate_legacy_profile(&self) -> std::io::Result<bool> {
        if self.profile_dir.exists() {
            return Ok(false);
        }
        let legacy_profile = self.legacy_data_dir.join("engine");
        if !legacy_profile.is_dir() {
            return Ok(false);
        }

        // Skip transient Chromium lock/socket files so we never copy active locks.
        copy_dir_filtered(&legacy_profile, &self.profile_dir)?;
        Ok(true)
    }
}

#[derive(Debug, Clone)]
pub struct DaemonTuning {
    pub recycle_heap_mb: u64,
    pub recycle_hours: u64,
    pub idle_stop_minutes: u64,
    pub orphan_seconds: u64,
    pub signin_max_seconds: u64,
    pub art_cache_max_bytes: u64,
    pub art_fetch_concurrency: usize,
}

impl DaemonTuning {
    pub fn from_env() -> Self {
        Self {
            recycle_heap_mb: env_u64("SWAMPBOX_RECYCLE_HEAP_MB", 180, 100, 4000),
            recycle_hours: env_u64("SWAMPBOX_RECYCLE_HOURS", 12, 1, 168),
            idle_stop_minutes: env_u64("SWAMPBOX_IDLE_STOP_MIN", 10, 0, 1440),
            orphan_seconds: env_u64("SWAMPBOX_ORPHAN_SECONDS", 0, 0, 3600),
            signin_max_seconds: env_u64("SWAMPBOX_SIGNIN_MAX", 600, 10, 3600),
            art_cache_max_bytes: env_u64("SWAMPBOX_ART_CACHE_MB", 150, 10, 2000) * 1024 * 1024,
            art_fetch_concurrency: env_u64("SWAMPBOX_ART_CONCURRENCY", 4, 1, 16) as usize,
        }
    }
}

/// Discover all installed Chromium-family browsers on this machine.
pub fn installed_browsers() -> Vec<String> {
    BROWSER_CANDIDATES
        .iter()
        .filter(|path| is_executable(Path::new(path)))
        .map(|s| (*s).to_string())
        .collect()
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

pub fn is_brave_browser(path: &Path) -> bool {
    path.file_name()
        .and_then(|n| n.to_str())
        .is_some_and(|n| n.to_ascii_lowercase().contains("brave"))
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

fn copy_dir_filtered(src: &Path, dst: &Path) -> std::io::Result<()> {
    const SKIP_NAMES: &[&str] = &[
        "SingletonLock",
        "SingletonCookie",
        "SingletonSocket",
        "RunningChromeVersion",
        "LOCK",
        "Cache",
        "Code Cache",
        "GPUCache",
        "GrShaderCache",
        "GraphiteDawnCache",
        "ShaderCache",
        "Crash Reports",
    ];

    fs::create_dir_all(dst)?;
    for entry in fs::read_dir(src)? {
        let entry = entry?;
        let name = entry.file_name();
        if let Some(name_str) = name.to_str()
            && SKIP_NAMES.contains(&name_str)
        {
            continue;
        }
        let file_type = entry.file_type()?;
        let src_path = entry.path();
        let dst_path = dst.join(&name);

        if file_type.is_symlink() {
            continue;
        }
        if file_type.is_dir() {
            copy_dir_filtered(&src_path, &dst_path)?;
        } else if file_type.is_file() {
            let _ = fs::copy(&src_path, &dst_path);
        }
    }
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

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::tempdir;

    #[test]
    fn legacy_profile_migration_skips_singleton_locks_and_caches() {
        let tmp = tempdir().unwrap();
        let legacy = tmp.path().join("legacy/engine");
        fs::create_dir_all(legacy.join("Swampbox")).unwrap();
        fs::create_dir_all(legacy.join("Cache")).unwrap();
        fs::write(legacy.join("Swampbox/Cookies"), b"cookie-data").unwrap();
        fs::write(legacy.join("SingletonLock"), b"lock").unwrap();
        fs::write(legacy.join("Cache/bigfile"), b"cache").unwrap();

        let paths = Paths {
            data_dir: tmp.path().join("new"),
            legacy_data_dir: tmp.path().join("legacy"),
            cache_dir: tmp.path().join("cache"),
            art_cache_dir: tmp.path().join("cache/art"),
            state_dir: tmp.path().join("state"),
            runtime_dir: tmp.path().join("run"),
            profile_dir: tmp.path().join("new/engine"),
            socket_path: tmp.path().join("run/bridge.sock"),
            lock_path: tmp.path().join("run/bridge.lock"),
        };

        assert!(paths.maybe_migrate_legacy_profile().unwrap());
        assert!(paths.profile_dir.join("Swampbox/Cookies").is_file());
        assert!(!paths.profile_dir.join("SingletonLock").exists());
        assert!(!paths.profile_dir.join("Cache").exists());
        // Second call is a no-op because destination now exists.
        assert!(!paths.maybe_migrate_legacy_profile().unwrap());
    }
}
