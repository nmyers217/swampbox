use std::path::PathBuf;

use log::info;
use serde::{Deserialize, Deserializer, Serialize, Serializer};
use serde_json::{Map, Value, json};
use swampbox_core::model::{AccountSnapshot, EqConfig, RepeatMode, Track};
use swampbox_core::{now_ms, write_json_0600};

use super::EngineController;

#[derive(Debug, Clone)]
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

impl Serialize for PersistedPlayback {
    fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        json!({
            "account_key": self.account_key,
            "queue_items": self.queue_items,
            "queue_index": self.queue_index,
            "position": self.position,
            "duration": self.duration,
            "volume": self.volume,
            "muted": self.muted,
            "repeat": self.repeat,
            "shuffled": self.shuffled,
            "eq": self.eq,
        })
        .serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for PersistedPlayback {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> Result<Self, D::Error> {
        let mut obj = Map::<String, Value>::deserialize(deserializer)?;
        let account_key = obj
            .get("account_key")
            .and_then(Value::as_str)
            .ok_or_else(|| serde::de::Error::missing_field("account_key"))?
            .to_string();
        let queue_items: Vec<Track> = obj
            .remove("queue_items")
            .and_then(|v| serde_json::from_value(v).ok())
            .unwrap_or_default();
        let queue_index = obj.get("queue_index").and_then(Value::as_i64).unwrap_or(-1);
        let position = obj.get("position").and_then(Value::as_f64).unwrap_or(0.0);
        let duration = obj.get("duration").and_then(Value::as_f64).unwrap_or(0.0);
        let volume = obj
            .get("volume")
            .and_then(Value::as_u64)
            .map_or(80, |v| v.min(100) as u8);
        let muted = obj.get("muted").and_then(Value::as_bool).unwrap_or(false);
        let repeat = obj
            .get("repeat")
            .and_then(Value::as_str)
            .and_then(RepeatMode::parse_str)
            .unwrap_or_default();
        let shuffled = obj
            .get("shuffled")
            .and_then(Value::as_bool)
            .unwrap_or(false);
        let eq = obj
            .remove("eq")
            .and_then(|v| serde_json::from_value(v).ok())
            .unwrap_or_default();
        Ok(Self {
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
        })
    }
}

fn account_key(acct: &AccountSnapshot) -> String {
    format!("{}:{}", acct.signed_in, acct.delegated_session_id)
}

impl EngineController {
    fn playback_state_path(&self) -> PathBuf {
        self.0.paths.data_dir.join("playback_state.json")
    }

    pub(super) fn clear_playback_state(&self) {
        let _ = std::fs::remove_file(self.playback_state_path());
    }

    pub(super) async fn save_playback_state(&self) {
        let snap = {
            let mut st = self.0.state.write().await;
            st.pb.last_saved_ms = now_ms();
            PersistedPlayback {
                account_key: account_key(&st.account),
                queue_items: st.queue.items.clone(),
                queue_index: st.queue.json_index(),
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

        let restored_vid = {
            let mut st = self.0.state.write().await;
            if saved.account_key != account_key(&st.account) {
                return;
            }
            st.pb.volume = saved.volume;
            st.pb.muted = saved.muted;
            st.pb.repeat = saved.repeat;
            st.pb.shuffled = saved.shuffled;
            st.pb.eq = saved.eq;
            st.pb.playing = false;
            st.pb.buffering = false;
            st.pb.track_loaded = false;
            st.pb.ended = false;
            st.pb.at_ms = now_ms();

            let valid_idx = usize::try_from(saved.queue_index)
                .ok()
                .filter(|&i| i < saved.queue_items.len());
            if let Some(idx) = valid_idx {
                st.pb.position = saved.position.max(0.0);
                st.pb.duration = saved.duration.max(0.0);
                st.queue.items = saved.queue_items;
                st.queue.index = Some(idx);
                st.queue.version += 1;
                info!(
                    "restored previous session ({} queued tracks, paused at {:.1}s)",
                    st.queue.items.len(),
                    saved.position
                );
                st.queue.current_video_id()
            } else {
                None
            }
        };

        if let Some(vid) = restored_vid {
            self.spawn_like_status_refresh(vid.clone());
            self.spawn_prewarm(vid);
        }
    }
}
