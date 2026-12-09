#![allow(clippy::cast_possible_wrap)]

use swampbox_core::error::{Result, SwampboxError};
use swampbox_core::model::{QueueAddMode, RepeatMode, Track};

#[derive(Debug, Clone)]
pub(crate) struct QueueState {
    pub(crate) items: Vec<Track>,
    pub(crate) index: i64,
    pub(crate) continuation: String,
    pub(crate) version: u64,
    pub(crate) playlist_id: String,
}

impl Default for QueueState {
    fn default() -> Self {
        Self {
            items: Vec::new(),
            index: -1,
            continuation: String::new(),
            version: 0,
            playlist_id: String::new(),
        }
    }
}

/// Deterministic-seed Fisher-Yates shuffle over a slice of tracks.
pub(crate) fn shuffle_slice(slice: &mut [Track], mut seed: u64) {
    seed = seed.wrapping_mul(6_364_136_223_846_793_005).wrapping_add(1);
    for i in (1..slice.len()).rev() {
        seed = seed.wrapping_mul(6_364_136_223_846_793_005).wrapping_add(1);
        let j = (seed as usize) % (i + 1);
        slice.swap(i, j);
    }
}

impl QueueState {
    pub(crate) fn clear(&mut self) {
        self.items.clear();
        self.index = -1;
        self.continuation.clear();
        self.version += 1;
    }

    pub(crate) fn current_track(&self) -> Option<&Track> {
        (self.index >= 0)
            .then(|| self.items.get(self.index as usize))
            .flatten()
    }

    pub(crate) fn current_video_id(&self) -> Option<String> {
        self.current_track()
            .map(|t| t.video_id.clone())
            .filter(|v| !v.is_empty())
    }

    pub(crate) fn add(&mut self, entries: Vec<Track>, mode: QueueAddMode) -> usize {
        let added = entries.len();
        if added == 0 {
            return 0;
        }
        match mode {
            QueueAddMode::Next => {
                let insert_at = ((self.index + 1).max(0) as usize).min(self.items.len());
                for (offset, item) in entries.into_iter().enumerate() {
                    self.items.insert(insert_at + offset, item);
                }
            }
            QueueAddMode::End => {
                self.items.extend(entries);
            }
        }
        self.version += 1;
        added
    }

    pub(crate) fn move_item(&mut self, from: usize, to: usize) -> Result<bool> {
        if from >= self.items.len() || to >= self.items.len() {
            return Err(SwampboxError::bad_args("out-of-range"));
        }
        if from == to {
            return Ok(false);
        }
        let active_vid = self
            .items
            .get(self.index.max(0) as usize)
            .map(|t| t.video_id.clone())
            .filter(|v| !v.is_empty());
        let item = self.items.remove(from);
        self.items.insert(to, item);
        if let Some(vid) = active_vid
            && let Some(pos) = self.items.iter().position(|t| t.video_id == vid)
        {
            self.index = pos as i64;
        }
        self.version += 1;
        Ok(true)
    }

    pub(crate) fn remove(&mut self, index: usize) -> Result<()> {
        if index >= self.items.len() {
            return Err(SwampboxError::bad_args("out-of-range"));
        }
        if index as i64 == self.index {
            return Err(SwampboxError::bad_args("cannot remove active song"));
        }
        self.items.remove(index);
        if (index as i64) < self.index {
            self.index -= 1;
        }
        self.version += 1;
        Ok(())
    }

    /// Shuffle all tracks after the currently playing index. Returns `true` if the tail was shuffled.
    pub(crate) fn shuffle_tail(&mut self, seed: u64) -> bool {
        if self.items.len() <= 2 {
            return false;
        }
        let cur_idx = self.index.max(0) as usize;
        if cur_idx + 1 < self.items.len() {
            shuffle_slice(&mut self.items[cur_idx + 1..], seed);
            self.version += 1;
            true
        } else {
            false
        }
    }

    /// Compute the next track index and videoId for prefetch / gapless transitions.
    pub(crate) fn next_track_target(&self, repeat: RepeatMode) -> Option<(usize, String)> {
        if self.items.is_empty() || self.index < 0 {
            return None;
        }
        let idx = match repeat {
            RepeatMode::One => Some(self.index as usize),
            RepeatMode::All => Some(((self.index + 1) as usize) % self.items.len()),
            RepeatMode::None => {
                let next = (self.index + 1) as usize;
                (next < self.items.len()).then_some(next)
            }
        }?;
        let vid = self.items.get(idx)?.video_id.as_str();
        if vid.is_empty() {
            return None;
        }
        Some((idx, vid.to_string()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample_queue(index: i64) -> QueueState {
        QueueState {
            items: vec![
                Track::minimal("aaa", "", ""),
                Track::minimal("bbb", "", ""),
                Track::minimal("ccc", "", ""),
            ],
            index,
            ..QueueState::default()
        }
    }

    #[test]
    fn next_track_target_respects_repeat_modes() {
        let mid = sample_queue(1);
        assert_eq!(
            mid.next_track_target(RepeatMode::None),
            Some((2, "ccc".to_string()))
        );
        assert_eq!(
            mid.next_track_target(RepeatMode::All),
            Some((2, "ccc".to_string()))
        );
        assert_eq!(
            mid.next_track_target(RepeatMode::One),
            Some((1, "bbb".to_string()))
        );

        let last = sample_queue(2);
        assert_eq!(last.next_track_target(RepeatMode::None), None);
        assert_eq!(
            last.next_track_target(RepeatMode::All),
            Some((0, "aaa".to_string()))
        );
        assert_eq!(
            last.next_track_target(RepeatMode::One),
            Some((2, "ccc".to_string()))
        );

        let empty = QueueState::default();
        assert_eq!(empty.next_track_target(RepeatMode::All), None);
    }

    fn ids(q: &QueueState) -> Vec<&str> {
        q.items.iter().map(|t| t.video_id.as_str()).collect()
    }

    #[test]
    fn queue_add_next_and_end_modes() {
        let mut q = sample_queue(1); // active is "bbb"
        let v0 = q.version;

        // Add Next inserts immediately after current index (1 -> index 2)
        let added = q.add(
            vec![Track::minimal("x1", "", ""), Track::minimal("x2", "", "")],
            QueueAddMode::Next,
        );
        assert_eq!(added, 2);
        assert_eq!(ids(&q), vec!["aaa", "bbb", "x1", "x2", "ccc"]);
        assert_eq!(q.index, 1);
        assert_eq!(q.version, v0 + 1);

        // Add End appends at tail
        let added = q.add(vec![Track::minimal("z1", "", "")], QueueAddMode::End);
        assert_eq!(added, 1);
        assert_eq!(ids(&q), vec!["aaa", "bbb", "x1", "x2", "ccc", "z1"]);
        assert_eq!(q.version, v0 + 2);

        // Adding empty vec is a no-op and does not bump version
        assert_eq!(q.add(vec![], QueueAddMode::End), 0);
        assert_eq!(q.version, v0 + 2);

        // Adding Next on an empty queue inserts at 0
        let mut empty = QueueState::default();
        assert_eq!(
            empty.add(vec![Track::minimal("first", "", "")], QueueAddMode::Next),
            1
        );
        assert_eq!(ids(&empty), vec!["first"]);
    }

    #[test]
    fn queue_move_preserves_active_track_index() {
        let mut q = sample_queue(1); // active = "bbb"
        let v0 = q.version;

        // Moving active track from 1 -> 2 updates index to 2
        assert!(q.move_item(1, 2).unwrap());
        assert_eq!(ids(&q), vec!["aaa", "ccc", "bbb"]);
        assert_eq!(q.index, 2);
        assert_eq!(q.version, v0 + 1);

        // Moving track before active (0 -> 2) shifts active left to 1
        assert!(q.move_item(0, 2).unwrap());
        assert_eq!(ids(&q), vec!["ccc", "bbb", "aaa"]);
        assert_eq!(q.index, 1);

        // Same index is a no-op
        assert!(!q.move_item(1, 1).unwrap());
        assert_eq!(q.version, v0 + 2);

        // Out of range returns Err
        assert!(q.move_item(0, 99).is_err());
        assert!(q.move_item(99, 0).is_err());
    }

    #[test]
    fn queue_remove_adjusts_index_and_protects_active() {
        let mut q = sample_queue(1); // active = "bbb"
        let v0 = q.version;

        // Cannot remove active track
        assert!(q.remove(1).is_err());
        assert_eq!(q.version, v0);

        // Out-of-range fails
        assert!(q.remove(10).is_err());

        // Removing item before active decrements index
        q.remove(0).unwrap();
        assert_eq!(ids(&q), vec!["bbb", "ccc"]);
        assert_eq!(q.index, 0);
        assert_eq!(q.version, v0 + 1);

        // Removing item after active keeps index unchanged
        q.remove(1).unwrap();
        assert_eq!(ids(&q), vec!["bbb"]);
        assert_eq!(q.index, 0);
        assert_eq!(q.version, v0 + 2);
    }

    #[test]
    fn queue_shuffle_only_permutes_tail_after_active() {
        let mut q = QueueState {
            items: (0..10)
                .map(|i| Track::minimal(format!("v{i}"), "", ""))
                .collect(),
            index: 2,
            ..QueueState::default()
        };
        let v0 = q.version;

        assert!(q.shuffle_tail(42));
        assert_eq!(q.version, v0 + 1);
        // Tracks 0..=2 stay fixed
        assert_eq!(q.items[0].video_id, "v0");
        assert_eq!(q.items[1].video_id, "v1");
        assert_eq!(q.items[2].video_id, "v2");

        // Tail contains the exact same set of tracks, permuted
        let mut tail_ids: Vec<String> = q.items[3..].iter().map(|t| t.video_id.clone()).collect();
        let original_tail: Vec<String> = (3..10).map(|i| format!("v{i}")).collect();
        assert_ne!(tail_ids, original_tail);
        tail_ids.sort();
        assert_eq!(tail_ids, original_tail);

        // Queue with <= 2 items does not shuffle
        let mut tiny = QueueState {
            items: vec![Track::minimal("a", "", ""), Track::minimal("b", "", "")],
            index: 0,
            ..QueueState::default()
        };
        assert!(!tiny.shuffle_tail(42));
    }
}
