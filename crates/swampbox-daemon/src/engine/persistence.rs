use std::path::PathBuf;

use serde::{Deserialize, Serialize};
use swampbox_core::model::{EqConfig, RepeatMode, Track};
use tracing::info;

use super::{EngineController, now_ms};
use crate::player::PlayerCmd;

#[derive(Debug, Clone, Serialize, Deserialize)]
struct PersistedPlayback {
    account_key: String,
    queue_items: Vec<Track>,
    queue_index: i64,
    position: f64,
    duration: f64,
    volume: u8,
    muted: bool,
    repeat: RepeatMode,
    shuffled: bool,
    eq: EqConfig,
}

impl EngineController {
    fn playback_state_path(&self) -> PathBuf {
        self.paths.data_dir.join("playback_state.json")
    }

    async fn current_account_key(&self) -> String {
        let acct = self.account_snap.read().await;
        format!("{}:{}", acct.signed_in, acct.delegated_session_id)
    }

    pub(super) fn clear_playback_state(&self) {
        let _ = std::fs::remove_file(self.playback_state_path());
    }

    pub(super) async fn save_playback_state(&self) {
        let account_key = self.current_account_key().await;
        let (queue_items, queue_index) = {
            let q = self.queue.read().await;
            (q.items.clone(), q.index)
        };
        let (position, duration, volume, muted, repeat, shuffled, eq) = {
            let mut pb = self.playback.write().await;
            pb.last_saved_ms = now_ms();
            (
                pb.position,
                pb.duration,
                pb.volume,
                pb.muted,
                pb.repeat,
                pb.shuffled,
                pb.eq.clone(),
            )
        };

        let snap = PersistedPlayback {
            account_key,
            queue_items,
            queue_index,
            position,
            duration,
            volume,
            muted,
            repeat,
            shuffled,
            eq,
        };

        let path = self.playback_state_path();
        let Ok(json) = serde_json::to_vec(&snap) else {
            return;
        };
        let tmp = path.with_extension("json.tmp");
        if let Some(parent) = path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        if std::fs::write(&tmp, &json).is_ok() {
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                let _ = std::fs::set_permissions(&tmp, std::fs::Permissions::from_mode(0o600));
            }
            let _ = std::fs::rename(&tmp, &path);
        }
    }

    pub(super) async fn restore_playback_state(&self) {
        let path = self.playback_state_path();
        let Ok(bytes) = std::fs::read(&path) else {
            return;
        };
        let Ok(saved) = serde_json::from_slice::<PersistedPlayback>(&bytes) else {
            return;
        };

        let cur_key = self.current_account_key().await;
        if saved.account_key != cur_key {
            return;
        }

        let _ = self.send_player(PlayerCmd::SetVolume(saved.volume)).await;
        let _ = self.send_player(PlayerCmd::SetMuted(saved.muted)).await;
        let _ = self.send_player(PlayerCmd::SetEq(saved.eq.clone())).await;

        {
            let mut pb = self.playback.write().await;
            pb.volume = saved.volume;
            pb.muted = saved.muted;
            pb.repeat = saved.repeat;
            pb.shuffled = saved.shuffled;
            pb.eq = saved.eq;
            pb.playing = false;
            pb.buffering = false;
            pb.track_loaded = false;
            pb.ended = false;
            pb.at_ms = now_ms();

            if !saved.queue_items.is_empty()
                && saved.queue_index >= 0
                && (saved.queue_index as usize) < saved.queue_items.len()
            {
                pb.position = saved.position.max(0.0);
                pb.duration = saved.duration.max(0.0);
            }
        }

        if !saved.queue_items.is_empty()
            && saved.queue_index >= 0
            && (saved.queue_index as usize) < saved.queue_items.len()
        {
            let mut q = self.queue.write().await;
            q.items = saved.queue_items;
            q.index = saved.queue_index;
            let restored_vid = q
                .items
                .get(saved.queue_index as usize)
                .map(|t| t.video_id.clone())
                .filter(|v| !v.is_empty());
            q.version += 1;
            info!(
                "restored previous session ({} queued tracks, paused at {:.1}s)",
                q.items.len(),
                saved.position
            );
            drop(q);
            if let Some(vid) = restored_vid {
                self.spawn_like_status_refresh(vid);
            }
        }
    }
}
