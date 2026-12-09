use std::path::PathBuf;

use log::info;
use serde::{Deserialize, Serialize};
use swampbox_core::model::{EqConfig, RepeatMode, Track};
use swampbox_core::{now_ms, write_json_0600};

use super::EngineController;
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

    pub(super) fn clear_playback_state(&self) {
        let _ = std::fs::remove_file(self.playback_state_path());
    }

    pub(super) async fn save_playback_state(&self) {
        let snap = {
            let mut st = self.state.write().await;
            st.pb.last_saved_ms = now_ms();
            PersistedPlayback {
                account_key: format!(
                    "{}:{}",
                    st.account.signed_in, st.account.delegated_session_id
                ),
                queue_items: st.queue.items.clone(),
                queue_index: st.queue.index,
                position: st.pb.position,
                duration: st.pb.duration,
                volume: st.pb.volume,
                muted: st.pb.muted,
                repeat: st.pb.repeat,
                shuffled: st.pb.shuffled,
                eq: st.pb.eq.clone(),
            }
        };

        let _ = write_json_0600(&self.playback_state_path(), &snap, false);
    }

    pub(super) async fn restore_playback_state(&self) {
        let Ok(bytes) = std::fs::read(self.playback_state_path()) else {
            return;
        };
        let Ok(saved) = serde_json::from_slice::<PersistedPlayback>(&bytes) else {
            return;
        };

        let (vol, muted, eq, restored_vid) = {
            let mut st = self.state.write().await;
            let cur_key = format!(
                "{}:{}",
                st.account.signed_in, st.account.delegated_session_id
            );
            if saved.account_key != cur_key {
                return;
            }
            st.pb.volume = saved.volume;
            st.pb.muted = saved.muted;
            st.pb.repeat = saved.repeat;
            st.pb.shuffled = saved.shuffled;
            st.pb.eq = saved.eq.clone();
            st.pb.playing = false;
            st.pb.buffering = false;
            st.pb.track_loaded = false;
            st.pb.ended = false;
            st.pb.at_ms = now_ms();

            let has_valid_q = !saved.queue_items.is_empty()
                && saved.queue_index >= 0
                && (saved.queue_index as usize) < saved.queue_items.len();
            let restored_vid = if has_valid_q {
                st.pb.position = saved.position.max(0.0);
                st.pb.duration = saved.duration.max(0.0);
                st.queue.items = saved.queue_items;
                st.queue.index = saved.queue_index;
                st.queue.version += 1;
                info!(
                    "restored previous session ({} queued tracks, paused at {:.1}s)",
                    st.queue.items.len(),
                    saved.position
                );
                st.queue
                    .items
                    .get(saved.queue_index as usize)
                    .map(|t| t.video_id.clone())
                    .filter(|v| !v.is_empty())
            } else {
                None
            };
            (saved.volume, saved.muted, saved.eq, restored_vid)
        };

        let _ = self.send_player(PlayerCmd::SetVolume(vol)).await;
        let _ = self.send_player(PlayerCmd::SetMuted(muted)).await;
        let _ = self.send_player(PlayerCmd::SetEq(eq)).await;
        if let Some(vid) = restored_vid {
            self.spawn_like_status_refresh(vid);
        }
    }
}
