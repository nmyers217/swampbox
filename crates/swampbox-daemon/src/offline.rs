use std::collections::{HashMap, HashSet, VecDeque};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;

use log::{debug, info, warn};
use serde::{Deserialize, Deserializer, Serialize, Serializer};
use serde_json::{Map, Value, json};
use swampbox_core::error::{Result, SwampboxError};
use swampbox_core::model::Track;
use swampbox_core::protocol::ServerEvent;
use swampbox_core::{create_dir_0700, now_ms, write_json_0600};
use tokio::sync::{Mutex, broadcast};
use tokio::task::JoinSet;

use crate::art::ArtCache;
use crate::http::HttpClient;
use crate::stream::{ResolvedStream, StreamResolver};

const INDEX_VERSION: u32 = 1;
const DOWNLOAD_TIMEOUT: Duration = Duration::from_secs(120);

#[derive(Debug, Clone)]
pub struct OfflineTrackEntry {
    pub track: Track,
    pub file_name: String,
    pub size_bytes: u64,
    pub mime: String,
    pub itag: u32,
    pub duration_secs: f64,
    pub loudness_db: Option<f64>,
    pub downloaded_at_ms: u64,
    pub pinned_direct: bool,
}

impl Serialize for OfflineTrackEntry {
    fn serialize<S: Serializer>(&self, serializer: S) -> std::result::Result<S::Ok, S::Error> {
        json!({
            "track": self.track,
            "fileName": self.file_name,
            "sizeBytes": self.size_bytes,
            "mime": self.mime,
            "itag": self.itag,
            "durationSecs": self.duration_secs,
            "loudnessDb": self.loudness_db,
            "downloadedAtMs": self.downloaded_at_ms,
            "pinnedDirect": self.pinned_direct,
        })
        .serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for OfflineTrackEntry {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> std::result::Result<Self, D::Error> {
        let mut obj = Map::<String, Value>::deserialize(deserializer)?;
        let track: Track = obj
            .remove("track")
            .and_then(|v| serde_json::from_value(v).ok())
            .ok_or_else(|| serde::de::Error::missing_field("track"))?;
        let file_name = obj
            .get("fileName")
            .and_then(Value::as_str)
            .ok_or_else(|| serde::de::Error::missing_field("fileName"))?
            .to_string();
        let size_bytes = obj.get("sizeBytes").and_then(Value::as_u64).unwrap_or(0);
        let mime = obj
            .get("mime")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let itag = obj.get("itag").and_then(Value::as_u64).unwrap_or(0) as u32;
        let duration_secs = obj
            .get("durationSecs")
            .and_then(Value::as_f64)
            .unwrap_or(0.0);
        let loudness_db = obj.get("loudnessDb").and_then(Value::as_f64);
        let downloaded_at_ms = obj
            .get("downloadedAtMs")
            .and_then(Value::as_u64)
            .unwrap_or(0);
        let pinned_direct = obj
            .get("pinnedDirect")
            .and_then(Value::as_bool)
            .unwrap_or(false);
        Ok(Self {
            track,
            file_name,
            size_bytes,
            mime,
            itag,
            duration_secs,
            loudness_db,
            downloaded_at_ms,
            pinned_direct,
        })
    }
}

#[derive(Debug, Clone)]
pub struct PinnedCollection {
    pub id: String,
    pub kind: String,
    pub title: String,
    pub subtitle: String,
    pub thumb: String,
    pub playlist_id: String,
    pub track_ids: Vec<String>,
    pub pinned_at_ms: u64,
}

impl Serialize for PinnedCollection {
    fn serialize<S: Serializer>(&self, serializer: S) -> std::result::Result<S::Ok, S::Error> {
        json!({
            "id": self.id,
            "kind": self.kind,
            "title": self.title,
            "subtitle": self.subtitle,
            "thumb": self.thumb,
            "playlistId": self.playlist_id,
            "trackIds": self.track_ids,
            "pinnedAtMs": self.pinned_at_ms,
        })
        .serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for PinnedCollection {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> std::result::Result<Self, D::Error> {
        let mut obj = Map::<String, Value>::deserialize(deserializer)?;
        let id = obj
            .get("id")
            .and_then(Value::as_str)
            .ok_or_else(|| serde::de::Error::missing_field("id"))?
            .to_string();
        let kind = obj
            .get("kind")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let title = obj
            .get("title")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let subtitle = obj
            .get("subtitle")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let thumb = obj
            .get("thumb")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let playlist_id = obj
            .get("playlistId")
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
        let track_ids = obj
            .remove("trackIds")
            .and_then(|v| serde_json::from_value(v).ok())
            .unwrap_or_default();
        let pinned_at_ms = obj.get("pinnedAtMs").and_then(Value::as_u64).unwrap_or(0);
        Ok(Self {
            id,
            kind,
            title,
            subtitle,
            thumb,
            playlist_id,
            track_ids,
            pinned_at_ms,
        })
    }
}

#[derive(Debug, Clone)]
struct OfflineIndex {
    version: u32,
    tracks: HashMap<String, OfflineTrackEntry>,
    collections: HashMap<String, PinnedCollection>,
}

impl Serialize for OfflineIndex {
    fn serialize<S: Serializer>(&self, serializer: S) -> std::result::Result<S::Ok, S::Error> {
        json!({
            "version": self.version,
            "tracks": self.tracks,
            "collections": self.collections,
        })
        .serialize(serializer)
    }
}

impl<'de> Deserialize<'de> for OfflineIndex {
    fn deserialize<D: Deserializer<'de>>(deserializer: D) -> std::result::Result<Self, D::Error> {
        let mut obj = Map::<String, Value>::deserialize(deserializer)?;
        let version = obj
            .get("version")
            .and_then(Value::as_u64)
            .unwrap_or(u64::from(INDEX_VERSION)) as u32;
        let tracks = obj
            .remove("tracks")
            .and_then(|v| serde_json::from_value(v).ok())
            .unwrap_or_default();
        let collections = obj
            .remove("collections")
            .and_then(|v| serde_json::from_value(v).ok())
            .unwrap_or_default();
        Ok(Self {
            version,
            tracks,
            collections,
        })
    }
}

impl Default for OfflineIndex {
    fn default() -> Self {
        Self {
            version: INDEX_VERSION,
            tracks: HashMap::new(),
            collections: HashMap::new(),
        }
    }
}

#[derive(Debug, Clone)]
struct DownloadJob {
    track: Track,
    direct_pin: bool,
}

#[derive(Debug, Default)]
struct OfflineState {
    index: OfflineIndex,
    pending: VecDeque<DownloadJob>,
    active: HashMap<String, DownloadJob>,
    worker_running: bool,
    completed_in_batch: usize,
    total_in_batch: usize,
    failed_in_batch: usize,
    last_error: String,
}

impl OfflineState {
    fn total_bytes(&self) -> u64 {
        self.index.tracks.values().map(|t| t.size_bytes).sum()
    }

    fn reset_batch(&mut self) {
        self.completed_in_batch = 0;
        self.total_in_batch = 0;
        self.failed_in_batch = 0;
    }

    fn reset_batch_if_idle(&mut self) {
        if self.pending.is_empty() && self.active.is_empty() {
            self.reset_batch();
        }
    }

    fn is_referenced_by_collection(&self, video_id: &str) -> bool {
        self.index
            .collections
            .values()
            .any(|c| c.track_ids.iter().any(|id| id == video_id))
    }

    /// Remove audio files and index entries for tracks no longer referenced by any pin or collection.
    fn gc_unreferenced(&mut self, tracks_dir: &Path) {
        let doomed: Vec<String> = self
            .index
            .tracks
            .iter()
            .filter(|(vid, entry)| !entry.pinned_direct && !self.is_referenced_by_collection(vid))
            .map(|(vid, _)| vid.clone())
            .collect();

        for vid in doomed {
            if let Some(entry) = self.index.tracks.remove(&vid) {
                let path = tracks_dir.join(&entry.file_name);
                if let Err(e) = fs::remove_file(&path)
                    && e.kind() != std::io::ErrorKind::NotFound
                {
                    warn!(
                        "failed removing unreferenced offline file {}: {e}",
                        path.display()
                    );
                }
            }
        }

        let collections_ref: HashSet<String> = self
            .index
            .collections
            .values()
            .flat_map(|c| c.track_ids.iter().cloned())
            .collect();
        self.pending
            .retain(|job| job.direct_pin || collections_ref.contains(&job.track.video_id));
    }

    fn claim_worker(&mut self) -> bool {
        if self.worker_running || self.pending.is_empty() {
            false
        } else {
            self.worker_running = true;
            true
        }
    }
}

#[derive(Debug, Clone)]
pub struct OfflineStore {
    inner: Arc<OfflineStoreInner>,
}

#[derive(Debug)]
struct OfflineStoreInner {
    tracks_dir: PathBuf,
    index_path: PathBuf,
    max_bytes: AtomicU64,
    concurrency: usize,
    http: HttpClient,
    streams: StreamResolver,
    art: ArtCache,
    events_tx: broadcast::Sender<ServerEvent>,
    state: Mutex<OfflineState>,
    generation: AtomicU64,
}

impl OfflineStore {
    pub fn new(
        dir: &Path,
        max_bytes: u64,
        concurrency: usize,
        http: HttpClient,
        streams: StreamResolver,
        art: ArtCache,
        events_tx: broadcast::Sender<ServerEvent>,
    ) -> Self {
        let tracks_dir = dir.join("tracks");
        let index_path = dir.join("index.json");

        if let Err(e) = create_dir_0700(dir).and_then(|()| create_dir_0700(&tracks_dir)) {
            warn!(
                "failed initializing offline cache dir {}: {e}",
                dir.display()
            );
        }
        if let Ok(entries) = fs::read_dir(&tracks_dir) {
            for entry in entries.flatten() {
                let p = entry.path();
                if p.extension().and_then(|s| s.to_str()) == Some("part") {
                    let _ = fs::remove_file(p);
                }
            }
        }

        let mut index: OfflineIndex = fs::read_to_string(&index_path)
            .ok()
            .and_then(|raw| serde_json::from_str(&raw).ok())
            .unwrap_or_default();
        let before = index.tracks.len();
        index
            .tracks
            .retain(|_, entry| tracks_dir.join(&entry.file_name).is_file());
        if index.tracks.len() < before {
            debug!(
                "pruned {} missing offline audio entries on startup",
                before - index.tracks.len()
            );
            let _ = write_json_0600(&index_path, &index, true);
        }

        Self {
            inner: Arc::new(OfflineStoreInner {
                tracks_dir,
                index_path,
                max_bytes: AtomicU64::new(max_bytes),
                concurrency: concurrency.clamp(1, 6),
                http,
                streams,
                art,
                events_tx,
                state: Mutex::new(OfflineState {
                    index,
                    ..OfflineState::default()
                }),
                generation: AtomicU64::new(1),
            }),
        }
    }

    pub fn set_max_bytes(&self, max_bytes: u64) {
        self.inner.max_bytes.store(max_bytes, Ordering::Relaxed);
    }

    pub fn max_bytes(&self) -> u64 {
        self.inner.max_bytes.load(Ordering::Relaxed)
    }

    fn save_index(&self, index: &OfflineIndex) {
        let _ = write_json_0600(&self.inner.index_path, index, true);
    }

    fn spawn_worker_if(&self, should_spawn: bool) {
        if should_spawn {
            let store = self.clone();
            tokio::spawn(async move { store.run_worker().await });
        }
    }

    /// If `video_id` is cached locally and its file exists, return a `ResolvedStream`
    /// pointing to `file://<path>` for zero-network local playback.
    pub async fn get_playable(&self, video_id: &str) -> Option<ResolvedStream> {
        let entry = self
            .inner
            .state
            .lock()
            .await
            .index
            .tracks
            .get(video_id)
            .cloned()?;
        let path = self.inner.tracks_dir.join(&entry.file_name);
        if !path.is_file() {
            let mut guard = self.inner.state.lock().await;
            guard.index.tracks.remove(video_id);
            self.save_index(&guard.index);
            return None;
        }
        let author = entry
            .track
            .artists
            .first()
            .map_or_default(|a| a.name.clone());
        Some(ResolvedStream {
            url: format!("file://{}", path.display()),
            user_agent: String::new(),
            itag: entry.itag,
            mime: entry.mime,
            duration_secs: if entry.duration_secs > 0.0 {
                entry.duration_secs
            } else {
                entry.track.duration
            },
            loudness_db: entry.loudness_db,
            title: entry.track.title,
            author,
        })
    }

    pub async fn is_cached(&self, video_id: &str) -> bool {
        self.inner
            .state
            .lock()
            .await
            .index
            .tracks
            .contains_key(video_id)
    }

    pub async fn pin_track(&self, track: Track) -> Result<Value> {
        if track.video_id.is_empty() {
            return Err(SwampboxError::bad_args("track missing videoId"));
        }
        let thumb = track.thumb.clone();
        let spawn = {
            let mut guard = self.inner.state.lock().await;
            guard.last_error.clear();
            if let Some(existing) = guard.index.tracks.get_mut(&track.video_id) {
                existing.pinned_direct = true;
                merge_track_meta(&mut existing.track, &track);
                self.save_index(&guard.index);
            } else if let Some(job) = guard
                .pending
                .iter_mut()
                .find(|j| j.track.video_id == track.video_id)
            {
                job.direct_pin = true;
                merge_track_meta(&mut job.track, &track);
            } else if let Some(job) = guard.active.get_mut(&track.video_id) {
                job.direct_pin = true;
                merge_track_meta(&mut job.track, &track);
            } else {
                guard.reset_batch_if_idle();
                guard.pending.push_back(DownloadJob {
                    track,
                    direct_pin: true,
                });
                guard.total_in_batch += 1;
            }
            guard.claim_worker()
        };

        self.warm_art(thumb);
        self.spawn_worker_if(spawn);
        Ok(self.snapshot_and_broadcast().await)
    }

    pub async fn pin_collection(
        &self,
        mut collection: PinnedCollection,
        tracks: Vec<Track>,
    ) -> Result<Value> {
        if collection.id.is_empty() {
            return Err(SwampboxError::bad_args("collection missing id"));
        }

        let mut seen = HashSet::new();
        let mut unique_tracks = Vec::with_capacity(tracks.len());
        let mut track_ids = Vec::with_capacity(tracks.len());
        for t in tracks {
            if !t.video_id.is_empty() && seen.insert(t.video_id.clone()) {
                track_ids.push(t.video_id.clone());
                unique_tracks.push(t);
            }
        }
        collection.track_ids = track_ids;
        collection.pinned_at_ms = now_ms();

        let thumb = collection.thumb.clone();
        let spawn = {
            let mut guard = self.inner.state.lock().await;
            guard.last_error.clear();
            guard.reset_batch_if_idle();

            for t in unique_tracks {
                if let Some(existing) = guard.index.tracks.get_mut(&t.video_id) {
                    merge_track_meta(&mut existing.track, &t);
                    continue;
                }
                if guard.active.contains_key(&t.video_id)
                    || guard.pending.iter().any(|j| j.track.video_id == t.video_id)
                {
                    continue;
                }
                guard.pending.push_back(DownloadJob {
                    track: t,
                    direct_pin: false,
                });
                guard.total_in_batch += 1;
            }

            guard
                .index
                .collections
                .insert(collection.id.clone(), collection);
            self.save_index(&guard.index);
            guard.claim_worker()
        };

        self.warm_art(thumb);
        self.spawn_worker_if(spawn);
        Ok(self.snapshot_and_broadcast().await)
    }

    pub async fn unpin_track(&self, video_id: &str) -> Result<Value> {
        {
            let mut guard = self.inner.state.lock().await;
            if let Some(entry) = guard.index.tracks.get_mut(video_id) {
                entry.pinned_direct = false;
            }
            if let Some(job) = guard
                .pending
                .iter_mut()
                .find(|j| j.track.video_id == video_id)
            {
                job.direct_pin = false;
            }
            if let Some(job) = guard.active.get_mut(video_id) {
                job.direct_pin = false;
            }
            guard.gc_unreferenced(&self.inner.tracks_dir);
            self.save_index(&guard.index);
        }
        Ok(self.snapshot_and_broadcast().await)
    }

    pub async fn unpin_collection(&self, collection_id: &str) -> Result<Value> {
        {
            let mut guard = self.inner.state.lock().await;
            guard.index.collections.remove(collection_id);
            guard.gc_unreferenced(&self.inner.tracks_dir);
            self.save_index(&guard.index);
        }
        Ok(self.snapshot_and_broadcast().await)
    }

    pub async fn clear_all(&self) -> Result<Value> {
        self.inner.generation.fetch_add(1, Ordering::AcqRel);
        {
            let mut guard = self.inner.state.lock().await;
            guard.pending.clear();
            guard.active.clear();
            guard.reset_batch();
            guard.last_error.clear();
            guard.index = OfflineIndex::default();

            if let Ok(entries) = fs::read_dir(&self.inner.tracks_dir) {
                for entry in entries.flatten() {
                    let _ = fs::remove_file(entry.path());
                }
            }
            self.save_index(&guard.index);
        }
        Ok(self.snapshot_and_broadcast().await)
    }

    fn proxy_track_thumb(&self, mut track: Track) -> Track {
        if !track.thumb.is_empty()
            && let Some(proxied) = self.inner.art.proxy_url(&track.thumb)
        {
            track.thumb = proxied;
        }
        track
    }

    fn warm_art(&self, thumb: String) {
        if !thumb.is_empty() {
            let art = self.inner.art.clone();
            tokio::spawn(async move {
                let _ = art.fetch_to_disk(&thumb).await;
            });
        }
    }

    /// Return cached tracks ready for offline playback (with proxied artwork URLs).
    pub async fn tracks_for_playback(&self, collection_id: Option<&str>) -> Vec<Track> {
        let raw_tracks: Vec<Track> = {
            let guard = self.inner.state.lock().await;
            if let Some(cid) = collection_id {
                guard.index.collections.get(cid).map_or_else(Vec::new, |c| {
                    c.track_ids
                        .iter()
                        .filter_map(|vid| guard.index.tracks.get(vid).map(|e| e.track.clone()))
                        .collect()
                })
            } else {
                let mut entries: Vec<&OfflineTrackEntry> = guard.index.tracks.values().collect();
                entries.sort_by_key(|a| std::cmp::Reverse(a.downloaded_at_ms));
                entries.into_iter().map(|e| e.track.clone()).collect()
            }
        };
        raw_tracks
            .into_iter()
            .map(|t| self.proxy_track_thumb(t))
            .collect()
    }

    /// Look up a single cached track's metadata (for offline fallback in `play`).
    pub async fn cached_track(&self, video_id: &str) -> Option<Track> {
        let track = self
            .inner
            .state
            .lock()
            .await
            .index
            .tracks
            .get(video_id)
            .map(|e| e.track.clone())?;
        Some(self.proxy_track_thumb(track))
    }

    pub async fn snapshot_json(&self) -> Value {
        let guard = self.inner.state.lock().await;
        let total_bytes = guard.total_bytes();
        let max_bytes = self.max_bytes();

        let mut entries: Vec<&OfflineTrackEntry> = guard.index.tracks.values().collect();
        entries.sort_by_key(|a| std::cmp::Reverse(a.downloaded_at_ms));

        let track_ids: Vec<&str> = entries.iter().map(|e| e.track.video_id.as_str()).collect();
        let tracks_json: Vec<Value> = entries
            .iter()
            .map(|e| {
                let mut v = serde_json::to_value(&e.track).unwrap_or(Value::Null);
                if let Some(obj) = v.as_object_mut() {
                    obj.insert("sizeBytes".into(), json!(e.size_bytes));
                    obj.insert("downloadedAtMs".into(), json!(e.downloaded_at_ms));
                    obj.insert("pinnedDirect".into(), json!(e.pinned_direct));
                    obj.insert("offline".into(), json!(true));
                }
                v
            })
            .collect();

        let mut cols: Vec<&PinnedCollection> = guard.index.collections.values().collect();
        cols.sort_by_key(|a| std::cmp::Reverse(a.pinned_at_ms));
        let collections_json: Vec<Value> = cols
            .iter()
            .map(|c| {
                let (mut cached_count, mut size_bytes) = (0usize, 0u64);
                for vid in &c.track_ids {
                    if let Some(entry) = guard.index.tracks.get(vid) {
                        cached_count += 1;
                        size_bytes = size_bytes.saturating_add(entry.size_bytes);
                    }
                }
                json!({
                    "id": c.id,
                    "kind": c.kind,
                    "title": c.title,
                    "subtitle": c.subtitle,
                    "thumb": c.thumb,
                    "playlistId": c.playlist_id,
                    "totalCount": c.track_ids.len(),
                    "cachedCount": cached_count,
                    "sizeBytes": size_bytes,
                    "pinnedAtMs": c.pinned_at_ms,
                })
            })
            .collect();

        let downloading = !guard.active.is_empty() || !guard.pending.is_empty();
        let active_video_id = guard.active.keys().next().cloned().unwrap_or_default();

        let mut out = json!({
            "trackIds": track_ids,
            "tracks": tracks_json,
            "collections": collections_json,
            "totalBytes": total_bytes,
            "trackCount": entries.len(),
            "maxBytes": max_bytes,
            "downloading": downloading,
            "pendingCount": guard.pending.len() + guard.active.len(),
            "activeVideoId": active_video_id,
            "completedCount": guard.completed_in_batch,
            "totalQueued": guard.total_in_batch,
            "failedCount": guard.failed_in_batch,
            "lastError": guard.last_error,
        });
        drop(guard);
        self.inner.art.rewrite_json(&mut out);
        out
    }

    async fn snapshot_and_broadcast(&self) -> Value {
        let snap = self.snapshot_json().await;
        let _ = self
            .inner
            .events_tx
            .send(ServerEvent::new("offline", snap.clone()));
        snap
    }

    async fn run_worker(&self) {
        let mut join_set: JoinSet<(String, u64, std::result::Result<OfflineTrackEntry, String>)> =
            JoinSet::new();

        loop {
            while join_set.len() < self.inner.concurrency {
                let next_job = {
                    let mut guard = self.inner.state.lock().await;
                    let max_bytes = self.max_bytes();
                    if max_bytes > 0 && guard.total_bytes() >= max_bytes {
                        guard.pending.clear();
                        guard.last_error = "Offline storage limit reached".to_string();
                        None
                    } else if let Some(job) = guard.pending.pop_front() {
                        guard.active.insert(job.track.video_id.clone(), job.clone());
                        Some((job, self.inner.generation.load(Ordering::Acquire)))
                    } else {
                        None
                    }
                };

                let Some((job, epoch)) = next_job else {
                    break;
                };

                let store = self.clone();
                join_set.spawn(async move {
                    let vid = job.track.video_id.clone();
                    let res = store.download_one(job, epoch).await;
                    (vid, epoch, res)
                });
            }

            if join_set.is_empty() {
                let mut guard = self.inner.state.lock().await;
                if !guard.pending.is_empty() {
                    continue;
                }
                guard.worker_running = false;
                drop(guard);
                self.snapshot_and_broadcast().await;
                break;
            }

            if let Some(joined) = join_set.join_next().await {
                match joined {
                    Ok((vid, epoch, res)) => self.finish_download(vid, epoch, res).await,
                    Err(e) => warn!("offline download task panicked: {e}"),
                }
            }
        }
    }

    async fn finish_download(
        &self,
        vid: String,
        epoch: u64,
        res: std::result::Result<OfflineTrackEntry, String>,
    ) {
        let current_epoch = self.inner.generation.load(Ordering::Acquire);
        {
            let mut guard = self.inner.state.lock().await;
            let was_direct = guard.active.remove(&vid).is_some_and(|j| j.direct_pin);

            if epoch != current_epoch {
                if let Ok(entry) = res {
                    let _ = fs::remove_file(self.inner.tracks_dir.join(&entry.file_name));
                }
                return;
            }

            match res {
                Ok(mut entry) => {
                    entry.pinned_direct = was_direct;
                    if entry.pinned_direct || guard.is_referenced_by_collection(&vid) {
                        guard.index.tracks.insert(vid, entry);
                        guard.completed_in_batch += 1;
                        self.save_index(&guard.index);
                    } else {
                        let _ = fs::remove_file(self.inner.tracks_dir.join(&entry.file_name));
                    }
                }
                Err(msg) => {
                    warn!("offline download failed for {vid}: {msg}");
                    guard.failed_in_batch += 1;
                    guard.last_error = msg;
                }
            }
        }

        self.snapshot_and_broadcast().await;
    }

    async fn download_one(
        &self,
        mut job: DownloadJob,
        epoch: u64,
    ) -> std::result::Result<OfflineTrackEntry, String> {
        let vid = job.track.video_id.clone();
        let resolved = self
            .inner
            .streams
            .resolve(&vid)
            .await
            .map_err(|e| e.message)?;

        if self.inner.generation.load(Ordering::Acquire) != epoch {
            return Err("cancelled".to_string());
        }

        let ext = ext_for_mime(&resolved.mime);
        let file_name = format!("{vid}.{ext}");
        let final_path = self.inner.tracks_dir.join(&file_name);
        let part_path = self.inner.tracks_dir.join(format!("{vid}.part"));

        let mut req = self.inner.http.get(&resolved.url).timeout(DOWNLOAD_TIMEOUT);
        if !resolved.user_agent.is_empty() {
            req = req.header("User-Agent", &resolved.user_agent);
        }

        let max_bytes = self.max_bytes();
        let remaining_budget = if max_bytes > 0 {
            let cur = self.inner.state.lock().await.total_bytes();
            if cur >= max_bytes {
                return Err("Offline storage limit reached".to_string());
            }
            max_bytes - cur
        } else {
            0
        };

        let inner_cancel = Arc::clone(&self.inner);
        let dl = req
            .download_to_file(part_path.clone(), remaining_budget, move || {
                inner_cancel.generation.load(Ordering::Acquire) != epoch
            })
            .await;

        let written = match dl {
            Ok(out) if !(200..300).contains(&out.status) => {
                let _ = fs::remove_file(&part_path);
                return Err(format!("HTTP {}", out.status));
            }
            Ok(out) if out.written == 0 => {
                let _ = fs::remove_file(&part_path);
                return Err("empty audio stream".to_string());
            }
            Ok(out) if out.content_length.is_some_and(|cl| out.written < cl) => {
                let _ = fs::remove_file(&part_path);
                return Err(format!(
                    "truncated download ({}/{} bytes)",
                    out.written,
                    out.content_length.unwrap_or(0)
                ));
            }
            Ok(out) => {
                if let Err(e) = fs::rename(&part_path, &final_path) {
                    let _ = fs::remove_file(&part_path);
                    return Err(format!("rename offline file: {e}"));
                }
                out.written
            }
            Err(e) => {
                let _ = fs::remove_file(&part_path);
                return Err(if e.limit_exceeded {
                    "Offline storage limit reached".to_string()
                } else if e.cancelled {
                    "cancelled".to_string()
                } else {
                    format!("http download: {e}")
                });
            }
        };

        resolved.backfill_track(&mut job.track);
        if !job.track.thumb.is_empty() {
            let _ = self.inner.art.fetch_to_disk(&job.track.thumb).await;
        }

        info!(
            "cached offline track {vid} ({:.2} MB, itag={}, {ext})",
            written as f64 / (1024.0 * 1024.0),
            resolved.itag,
        );

        Ok(OfflineTrackEntry {
            track: job.track,
            file_name,
            size_bytes: written,
            mime: resolved.mime,
            itag: resolved.itag,
            duration_secs: resolved.duration_secs,
            loudness_db: resolved.loudness_db,
            downloaded_at_ms: now_ms(),
            pinned_direct: job.direct_pin,
        })
    }
}

fn ext_for_mime(mime: &str) -> &'static str {
    let lower = mime.to_ascii_lowercase();
    if lower.contains("webm") {
        "webm"
    } else if lower.contains("mp4") || lower.contains("m4a") || lower.contains("aac") {
        "m4a"
    } else if lower.contains("ogg") {
        "ogg"
    } else {
        "bin"
    }
}

fn merge_track_meta(dst: &mut Track, src: &Track) {
    if dst.title.is_empty() && !src.title.is_empty() {
        dst.title.clone_from(&src.title);
    }
    if dst.artists.is_empty() && !src.artists.is_empty() {
        dst.artists.clone_from(&src.artists);
    }
    if dst.album.is_none() && src.album.is_some() {
        dst.album.clone_from(&src.album);
    }
    if dst.duration <= 0.0 && src.duration > 0.0 {
        dst.duration = src.duration;
    }
    if dst.thumb.is_empty() && !src.thumb.is_empty() {
        dst.thumb.clone_from(&src.thumb);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::auth::AuthStore;
    use crate::ejs::EjsSolver;
    use crate::innertube::InnerTube;

    async fn test_store(dir: &Path) -> (OfflineStore, tokio::task::JoinHandle<()>) {
        let http = HttpClient::new();
        let (art, handle) = ArtCache::start(dir.join("art"), 10 * 1024 * 1024, 2, http.clone())
            .await
            .unwrap();
        let auth = AuthStore::load(dir.join("session.json"));
        let innertube = InnerTube::new(http.clone(), auth);
        let ejs = EjsSolver::new(&dir.join("ejs"));
        let streams = StreamResolver::new(innertube, ejs);
        let (events_tx, _) = broadcast::channel(16);
        let store = OfflineStore::new(
            &dir.join("offline"),
            100 * 1024 * 1024,
            2,
            http,
            streams,
            art,
            events_tx,
        );
        (store, handle)
    }

    fn seed_cached_track(store: &OfflineStore, vid: &str, pinned_direct: bool) -> PathBuf {
        let file_name = format!("{vid}.webm");
        let path = store.inner.tracks_dir.join(&file_name);
        fs::write(&path, b"fake-audio-payload").unwrap();
        let mut t = Track::minimal(vid, "", "");
        t.title = format!("Track {vid}");
        t.duration = 180.0;
        let entry = OfflineTrackEntry {
            track: t,
            file_name,
            size_bytes: 18,
            mime: "audio/webm; codecs=\"opus\"".to_string(),
            itag: 251,
            duration_secs: 180.0,
            loudness_db: Some(-1.2),
            downloaded_at_ms: now_ms(),
            pinned_direct,
        };
        let mut guard = store.inner.state.try_lock().unwrap();
        guard.index.tracks.insert(vid.to_string(), entry);
        store.save_index(&guard.index);
        path
    }

    #[test]
    fn refcounted_unpin_and_gc_preserves_shared_tracks() {
        crate::test_util::block_on(async {
            let tmp = crate::test_util::TempDir::new();
            let (store, handle) = test_store(tmp.path()).await;

            let p1 = seed_cached_track(&store, "vid_shared1", true);
            let p2 = seed_cached_track(&store, "vid_onlycol", false);

            {
                let mut guard = store.inner.state.lock().await;
                guard.index.collections.insert(
                    "liked".to_string(),
                    PinnedCollection {
                        id: "liked".to_string(),
                        kind: "liked".to_string(),
                        title: "Liked Songs".to_string(),
                        subtitle: String::new(),
                        thumb: String::new(),
                        playlist_id: "LM".to_string(),
                        track_ids: vec!["vid_shared1".to_string(), "vid_onlycol".to_string()],
                        pinned_at_ms: now_ms(),
                    },
                );
                store.save_index(&guard.index);
            }

            store.unpin_collection("liked").await.unwrap();
            assert!(p1.is_file());
            assert!(!p2.is_file());
            assert!(store.get_playable("vid_shared1").await.is_some());
            assert!(store.get_playable("vid_onlycol").await.is_none());

            store.unpin_track("vid_shared1").await.unwrap();
            assert!(!p1.is_file());
            assert!(store.get_playable("vid_shared1").await.is_none());
            handle.abort();
        });
    }

    #[test]
    fn get_playable_returns_file_url_and_prunes_missing() {
        crate::test_util::block_on(async {
            let tmp = crate::test_util::TempDir::new();
            let (store, handle) = test_store(tmp.path()).await;

            let path = seed_cached_track(&store, "vid_local01", true);
            let resolved = store.get_playable("vid_local01").await.expect("cached");
            assert!(resolved.url.starts_with("file://"));
            assert_eq!(resolved.itag, 251);
            assert_eq!(resolved.loudness_db, Some(-1.2));

            fs::remove_file(&path).unwrap();
            assert!(store.get_playable("vid_local01").await.is_none());
            assert!(!store.is_cached("vid_local01").await);
            handle.abort();
        });
    }

    #[test]
    fn clear_all_wipes_files_and_index() {
        crate::test_util::block_on(async {
            let tmp = crate::test_util::TempDir::new();
            let (store, handle) = test_store(tmp.path()).await;

            let path = seed_cached_track(&store, "vid_clear01", true);
            assert!(path.is_file());

            let snap = store.clear_all().await.unwrap();
            assert!(!path.is_file());
            assert_eq!(snap["trackCount"], 0);
            assert_eq!(snap["totalBytes"], 0);
            handle.abort();
        });
    }
}
