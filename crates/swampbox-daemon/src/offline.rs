use std::collections::{HashMap, HashSet, VecDeque};
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use reqwest::header;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use swampbox_core::error::{Result, SwampboxError};
use swampbox_core::model::Track;
use tokio::io::AsyncWriteExt;
use tokio::sync::{Mutex, broadcast};
use tokio::task::JoinSet;
use tracing::{debug, info, warn};

use crate::art::ArtCache;
use crate::engine::BroadcastMsg;
use crate::stream::{ResolvedStream, StreamResolver};

const INDEX_VERSION: u32 = 1;
const DOWNLOAD_TIMEOUT: Duration = Duration::from_secs(120);

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct OfflineTrackEntry {
    pub track: Track,
    pub file_name: String,
    pub size_bytes: u64,
    pub mime: String,
    pub itag: u32,
    pub bitrate: u64,
    pub duration_secs: f64,
    pub loudness_db: Option<f64>,
    pub downloaded_at_ms: u64,
    #[serde(default)]
    pub pinned_direct: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PinnedCollection {
    pub id: String,
    pub kind: String,
    pub title: String,
    #[serde(default)]
    pub subtitle: String,
    #[serde(default)]
    pub thumb: String,
    #[serde(default)]
    pub playlist_id: String,
    #[serde(default)]
    pub track_ids: Vec<String>,
    pub pinned_at_ms: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
struct OfflineIndex {
    version: u32,
    #[serde(default)]
    tracks: HashMap<String, OfflineTrackEntry>,
    #[serde(default)]
    collections: HashMap<String, PinnedCollection>,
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
    video_id: String,
    track: Track,
    direct_pin: bool,
}

#[derive(Debug, Default)]
struct OfflineState {
    index: OfflineIndex,
    /// Pending download queue (FIFO, deduplicated by `video_id`).
    pending: VecDeque<DownloadJob>,
    /// Tracks currently being downloaded by worker tasks.
    active: HashMap<String, DownloadJob>,
    /// Tracks that were directly pinned while awaiting download.
    pending_direct_pins: HashSet<String>,
    completed_in_batch: usize,
    total_in_batch: usize,
    failed_in_batch: usize,
    last_error: String,
}

impl OfflineState {
    fn total_bytes(&self) -> u64 {
        self.index.tracks.values().map(|t| t.size_bytes).sum()
    }

    fn is_referenced_by_collection(&self, video_id: &str) -> bool {
        self.index
            .collections
            .values()
            .any(|c| c.track_ids.iter().any(|id| id == video_id))
    }

    /// Remove audio files and index entries for tracks no longer referenced by any pin or collection.
    fn gc_unreferenced(&mut self, tracks_dir: &Path) -> Vec<String> {
        let mut removed = Vec::new();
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
                removed.push(vid);
            }
        }

        // Also drop pending jobs that are no longer needed.
        let collections_ref: HashSet<String> = self
            .index
            .collections
            .values()
            .flat_map(|c| c.track_ids.iter().cloned())
            .collect();
        let direct_ref = self.pending_direct_pins.clone();
        self.pending.retain(|job| {
            direct_ref.contains(&job.video_id) || collections_ref.contains(&job.video_id)
        });

        removed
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
    http: reqwest::Client,
    streams: StreamResolver,
    art: ArtCache,
    events_tx: broadcast::Sender<BroadcastMsg>,
    state: Mutex<OfflineState>,
    generation: AtomicU64,
    worker_running: AtomicBool,
}

impl OfflineStore {
    pub fn new(
        dir: &Path,
        max_bytes: u64,
        concurrency: usize,
        http: reqwest::Client,
        streams: StreamResolver,
        art: ArtCache,
        events_tx: broadcast::Sender<BroadcastMsg>,
    ) -> Self {
        let tracks_dir = dir.join("tracks");
        let index_path = dir.join("index.json");

        if let Err(e) = create_dir_0700(dir).and_then(|()| create_dir_0700(&tracks_dir)) {
            warn!(
                "failed initializing offline cache dir {}: {e}",
                dir.display()
            );
        }
        cleanup_part_files(&tracks_dir);

        let mut index = load_index(&index_path);
        let pruned = prune_missing_files(&mut index, &tracks_dir);
        if pruned > 0 {
            debug!("pruned {pruned} missing offline audio entries on startup");
            let _ = save_index(&index_path, &index);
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
                worker_running: AtomicBool::new(false),
            }),
        }
    }

    pub fn set_max_bytes(&self, max_bytes: u64) {
        self.inner.max_bytes.store(max_bytes, Ordering::Relaxed);
    }

    pub fn max_bytes(&self) -> u64 {
        self.inner.max_bytes.load(Ordering::Relaxed)
    }

    /// If `video_id` is cached locally and its file exists, return a `ResolvedStream`
    /// pointing to `file://<path>` for zero-network local playback.
    pub async fn get_playable(&self, video_id: &str) -> Option<ResolvedStream> {
        let entry = {
            let guard = self.inner.state.lock().await;
            guard.index.tracks.get(video_id).cloned()?
        };
        let path = self.inner.tracks_dir.join(&entry.file_name);
        if !path.is_file() {
            // File disappeared from disk; prune lazily.
            let mut guard = self.inner.state.lock().await;
            guard.index.tracks.remove(video_id);
            let _ = save_index(&self.inner.index_path, &guard.index);
            return None;
        }
        let author = entry
            .track
            .artists
            .first()
            .map_or_default(|a| a.name.clone());
        Some(ResolvedStream {
            video_id: video_id.to_string(),
            url: format!("file://{}", path.display()),
            user_agent: String::new(),
            itag: entry.itag,
            bitrate: entry.bitrate,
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
        let guard = self.inner.state.lock().await;
        guard.index.tracks.contains_key(video_id)
    }

    pub async fn pin_track(&self, track: Track) -> Result<Value> {
        if track.video_id.is_empty() {
            return Err(SwampboxError::bad_args("track missing videoId"));
        }
        let vid = track.video_id.clone();
        let mut need_worker = false;
        {
            let mut guard = self.inner.state.lock().await;
            guard.last_error.clear();
            if let Some(existing) = guard.index.tracks.get_mut(&vid) {
                existing.pinned_direct = true;
                merge_track_meta(&mut existing.track, &track);
                let _ = save_index(&self.inner.index_path, &guard.index);
            } else {
                guard.pending_direct_pins.insert(vid.clone());
                if let Some(job) = guard.pending.iter_mut().find(|j| j.video_id == vid) {
                    job.direct_pin = true;
                    merge_track_meta(&mut job.track, &track);
                } else if let Some(job) = guard.active.get_mut(&vid) {
                    job.direct_pin = true;
                    merge_track_meta(&mut job.track, &track);
                } else {
                    if guard.pending.is_empty() && guard.active.is_empty() {
                        guard.completed_in_batch = 0;
                        guard.total_in_batch = 0;
                        guard.failed_in_batch = 0;
                    }
                    guard.pending.push_back(DownloadJob {
                        video_id: vid,
                        track: track.clone(),
                        direct_pin: true,
                    });
                    guard.total_in_batch += 1;
                    need_worker = true;
                }
            }
        }

        if !track.thumb.is_empty() {
            let art = self.inner.art.clone();
            let thumb = track.thumb;
            tokio::spawn(async move {
                let _ = art.fetch_to_disk(&thumb).await;
            });
        }

        if need_worker {
            self.ensure_worker();
        }
        let snap = self.snapshot_json().await;
        self.broadcast_snapshot(&snap);
        Ok(snap)
    }

    pub async fn pin_collection(
        &self,
        mut collection: PinnedCollection,
        tracks: Vec<Track>,
    ) -> Result<Value> {
        if collection.id.is_empty() {
            return Err(SwampboxError::bad_args("collection missing id"));
        }

        // Deduplicate track IDs while preserving order.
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
        let need_worker = {
            let mut guard = self.inner.state.lock().await;
            guard.last_error.clear();
            let was_idle = guard.pending.is_empty() && guard.active.is_empty();
            if was_idle {
                guard.completed_in_batch = 0;
                guard.total_in_batch = 0;
                guard.failed_in_batch = 0;
            }

            let mut queued_any = false;
            for t in unique_tracks {
                let vid = t.video_id.clone();
                if let Some(existing) = guard.index.tracks.get_mut(&vid) {
                    merge_track_meta(&mut existing.track, &t);
                    continue;
                }
                if guard.active.contains_key(&vid)
                    || guard.pending.iter().any(|j| j.video_id == vid)
                {
                    continue;
                }
                guard.pending.push_back(DownloadJob {
                    video_id: vid,
                    track: t,
                    direct_pin: false,
                });
                guard.total_in_batch += 1;
                queued_any = true;
            }

            guard
                .index
                .collections
                .insert(collection.id.clone(), collection);
            let _ = save_index(&self.inner.index_path, &guard.index);
            queued_any
        };

        if !thumb.is_empty() {
            let art = self.inner.art.clone();
            tokio::spawn(async move {
                let _ = art.fetch_to_disk(&thumb).await;
            });
        }

        if need_worker {
            self.ensure_worker();
        }
        let snap = self.snapshot_json().await;
        self.broadcast_snapshot(&snap);
        Ok(snap)
    }

    pub async fn unpin_track(&self, video_id: &str) -> Result<Value> {
        {
            let mut guard = self.inner.state.lock().await;
            guard.pending_direct_pins.remove(video_id);
            if let Some(entry) = guard.index.tracks.get_mut(video_id) {
                entry.pinned_direct = false;
            }
            if let Some(job) = guard.pending.iter_mut().find(|j| j.video_id == video_id) {
                job.direct_pin = false;
            }
            if let Some(job) = guard.active.get_mut(video_id) {
                job.direct_pin = false;
            }
            guard.gc_unreferenced(&self.inner.tracks_dir);
            let _ = save_index(&self.inner.index_path, &guard.index);
        }
        let snap = self.snapshot_json().await;
        self.broadcast_snapshot(&snap);
        Ok(snap)
    }

    pub async fn unpin_collection(&self, collection_id: &str) -> Result<Value> {
        {
            let mut guard = self.inner.state.lock().await;
            guard.index.collections.remove(collection_id);
            guard.gc_unreferenced(&self.inner.tracks_dir);
            let _ = save_index(&self.inner.index_path, &guard.index);
        }
        let snap = self.snapshot_json().await;
        self.broadcast_snapshot(&snap);
        Ok(snap)
    }

    pub async fn clear_all(&self) -> Result<Value> {
        self.inner.generation.fetch_add(1, Ordering::AcqRel);
        {
            let mut guard = self.inner.state.lock().await;
            guard.pending.clear();
            guard.active.clear();
            guard.pending_direct_pins.clear();
            guard.completed_in_batch = 0;
            guard.total_in_batch = 0;
            guard.failed_in_batch = 0;
            guard.last_error.clear();
            guard.index = OfflineIndex::default();

            if let Ok(entries) = fs::read_dir(&self.inner.tracks_dir) {
                for entry in entries.flatten() {
                    let _ = fs::remove_file(entry.path());
                }
            }
            let _ = save_index(&self.inner.index_path, &guard.index);
        }
        let snap = self.snapshot_json().await;
        self.broadcast_snapshot(&snap);
        Ok(snap)
    }

    /// Return cached tracks ready for offline playback (with proxied artwork URLs).
    pub async fn tracks_for_playback(&self, collection_id: Option<&str>) -> Vec<Track> {
        let raw_tracks: Vec<Track> = {
            let guard = self.inner.state.lock().await;
            if let Some(cid) = collection_id {
                if let Some(col) = guard.index.collections.get(cid) {
                    col.track_ids
                        .iter()
                        .filter_map(|vid| guard.index.tracks.get(vid).map(|e| e.track.clone()))
                        .collect()
                } else {
                    Vec::new()
                }
            } else {
                let mut entries: Vec<&OfflineTrackEntry> = guard.index.tracks.values().collect();
                entries.sort_by_key(|a| std::cmp::Reverse(a.downloaded_at_ms));
                entries.into_iter().map(|e| e.track.clone()).collect()
            }
        };

        raw_tracks
            .into_iter()
            .map(|mut t| {
                if !t.thumb.is_empty()
                    && let Some(proxied) = self.inner.art.proxy_url(&t.thumb)
                {
                    t.thumb = proxied;
                }
                t
            })
            .collect()
    }

    /// Look up a single cached track's metadata (for offline fallback in `play`).
    pub async fn cached_track(&self, video_id: &str) -> Option<Track> {
        let mut track = {
            let guard = self.inner.state.lock().await;
            guard.index.tracks.get(video_id).map(|e| e.track.clone())?
        };
        if !track.thumb.is_empty()
            && let Some(proxied) = self.inner.art.proxy_url(&track.thumb)
        {
            track.thumb = proxied;
        }
        Some(track)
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
                let mut cached_count = 0usize;
                let mut size_bytes = 0u64;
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

    fn broadcast_snapshot(&self, snap: &Value) {
        let _ = self.inner.events_tx.send(BroadcastMsg {
            event: "offline".to_string(),
            data: snap.clone(),
        });
    }

    fn ensure_worker(&self) {
        if self
            .inner
            .worker_running
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return;
        }
        let store = self.clone();
        tokio::spawn(async move {
            store.run_worker().await;
        });
    }

    async fn run_worker(&self) {
        let mut join_set: JoinSet<(String, u64, std::result::Result<OfflineTrackEntry, String>)> =
            JoinSet::new();

        loop {
            // Fill up to `concurrency` active download tasks.
            while join_set.len() < self.inner.concurrency {
                let next_job = {
                    let mut guard = self.inner.state.lock().await;
                    let max_bytes = self.max_bytes();
                    if max_bytes > 0 && guard.total_bytes() >= max_bytes {
                        guard.pending.clear();
                        guard.pending_direct_pins.clear();
                        guard.last_error = "Offline storage limit reached".to_string();
                        None
                    } else if let Some(job) = guard.pending.pop_front() {
                        guard.active.insert(job.video_id.clone(), job.clone());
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
                    let vid = job.video_id.clone();
                    let res = store.download_one(job, epoch).await;
                    (vid, epoch, res)
                });
            }

            if join_set.is_empty() {
                self.inner.worker_running.store(false, Ordering::Release);
                // Re-check once after clearing flag to avoid missed wakeups.
                let has_more = !self.inner.state.lock().await.pending.is_empty();
                if has_more
                    && self
                        .inner
                        .worker_running
                        .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
                        .is_ok()
                {
                    continue;
                }
                let snap = self.snapshot_json().await;
                self.broadcast_snapshot(&snap);
                break;
            }

            if let Some(joined) = join_set.join_next().await {
                match joined {
                    Ok((vid, epoch, res)) => {
                        self.finish_download(vid, epoch, res).await;
                    }
                    Err(e) => {
                        warn!("offline download task panicked: {e}");
                    }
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
            let active_job = guard.active.remove(&vid);
            let was_direct = guard.pending_direct_pins.remove(&vid)
                || active_job.as_ref().is_some_and(|j| j.direct_pin);

            if epoch != current_epoch {
                // Cleared while downloading: delete file if it was written.
                if let Ok(entry) = res {
                    let _ = fs::remove_file(self.inner.tracks_dir.join(&entry.file_name));
                }
                return;
            }

            match res {
                Ok(mut entry) => {
                    entry.pinned_direct = was_direct;
                    let still_needed =
                        entry.pinned_direct || guard.is_referenced_by_collection(&vid);
                    if still_needed {
                        guard.index.tracks.insert(vid.clone(), entry);
                        guard.completed_in_batch += 1;
                        let _ = save_index(&self.inner.index_path, &guard.index);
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

        let snap = self.snapshot_json().await;
        self.broadcast_snapshot(&snap);
    }

    async fn download_one(
        &self,
        mut job: DownloadJob,
        epoch: u64,
    ) -> std::result::Result<OfflineTrackEntry, String> {
        let resolved = self
            .inner
            .streams
            .resolve(&job.video_id)
            .await
            .map_err(|e| e.message())?;

        if self.inner.generation.load(Ordering::Acquire) != epoch {
            return Err("cancelled".to_string());
        }

        let ext = ext_for_mime(&resolved.mime);
        let file_name = format!("{}.{ext}", job.video_id);
        let final_path = self.inner.tracks_dir.join(&file_name);
        let part_path = self.inner.tracks_dir.join(format!("{}.part", job.video_id));

        let mut req = self.inner.http.get(&resolved.url).timeout(DOWNLOAD_TIMEOUT);
        if !resolved.user_agent.is_empty() {
            req = req.header(header::USER_AGENT, &resolved.user_agent);
        }

        let mut resp = req.send().await.map_err(|e| format!("http send: {e}"))?;
        if !resp.status().is_success() {
            return Err(format!("HTTP {}", resp.status().as_u16()));
        }

        let expected_len = resp.content_length();
        let max_bytes = self.max_bytes();
        if max_bytes > 0
            && let Some(cl) = expected_len
        {
            let used = self.inner.state.lock().await.total_bytes();
            if used.saturating_add(cl) > max_bytes {
                return Err("Offline storage limit reached".to_string());
            }
        }

        let mut file = tokio::fs::File::create(&part_path)
            .await
            .map_err(|e| format!("create part file: {e}"))?;
        let mut written: u64 = 0;

        while let Some(chunk) = resp
            .chunk()
            .await
            .map_err(|e| format!("read stream: {e}"))?
        {
            if self.inner.generation.load(Ordering::Acquire) != epoch {
                let _ = tokio::fs::remove_file(&part_path).await;
                return Err("cancelled".to_string());
            }
            file.write_all(&chunk)
                .await
                .map_err(|e| format!("write part file: {e}"))?;
            written = written.saturating_add(chunk.len() as u64);
        }

        file.flush()
            .await
            .map_err(|e| format!("flush part file: {e}"))?;
        drop(file);

        if written == 0 {
            let _ = tokio::fs::remove_file(&part_path).await;
            return Err("empty audio stream".to_string());
        }
        if let Some(cl) = expected_len
            && written < cl
        {
            let _ = tokio::fs::remove_file(&part_path).await;
            return Err(format!("truncated download ({written}/{cl} bytes)"));
        }

        tokio::fs::rename(&part_path, &final_path)
            .await
            .map_err(|e| format!("rename offline file: {e}"))?;

        // Fill in any missing metadata from resolved stream.
        if job.track.title.is_empty() && !resolved.title.is_empty() {
            job.track.title = resolved.title.clone();
        }
        if job.track.artists.is_empty() && !resolved.author.is_empty() {
            job.track.artists.push(swampbox_core::model::TrackRef {
                name: resolved.author.clone(),
                id: String::new(),
            });
        }
        if job.track.duration <= 0.0 && resolved.duration_secs > 0.0 {
            job.track.duration = resolved.duration_secs;
        }

        // Warm artwork cache best-effort so cover art works offline.
        if !job.track.thumb.is_empty() {
            let _ = self.inner.art.fetch_to_disk(&job.track.thumb).await;
        }

        info!(
            "cached offline track {} ({:.2} MB, itag={}, {})",
            job.video_id,
            written as f64 / (1024.0 * 1024.0),
            resolved.itag,
            ext
        );

        Ok(OfflineTrackEntry {
            track: job.track,
            file_name,
            size_bytes: written,
            mime: resolved.mime,
            itag: resolved.itag,
            bitrate: resolved.bitrate,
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

fn create_dir_0700(path: &Path) -> std::io::Result<()> {
    fs::create_dir_all(path)?;
    fs::set_permissions(path, fs::Permissions::from_mode(0o700))?;
    Ok(())
}

fn cleanup_part_files(tracks_dir: &Path) {
    let Ok(entries) = fs::read_dir(tracks_dir) else {
        return;
    };
    for entry in entries.flatten() {
        let p = entry.path();
        if p.extension().and_then(|s| s.to_str()) == Some("part") {
            let _ = fs::remove_file(p);
        }
    }
}

fn load_index(path: &Path) -> OfflineIndex {
    let Ok(raw) = fs::read_to_string(path) else {
        return OfflineIndex::default();
    };
    serde_json::from_str(&raw).unwrap_or_default()
}

fn save_index(path: &Path, index: &OfflineIndex) -> std::io::Result<()> {
    let tmp = path.with_extension("json.tmp");
    let data = serde_json::to_vec_pretty(index)
        .map_err(|e| std::io::Error::new(std::io::ErrorKind::InvalidData, e))?;
    fs::write(&tmp, data)?;
    fs::set_permissions(&tmp, fs::Permissions::from_mode(0o600))?;
    fs::rename(&tmp, path)?;
    Ok(())
}

fn prune_missing_files(index: &mut OfflineIndex, tracks_dir: &Path) -> usize {
    let before = index.tracks.len();
    index
        .tracks
        .retain(|_, entry| tracks_dir.join(&entry.file_name).is_file());
    before.saturating_sub(index.tracks.len())
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_millis() as u64)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::auth::AuthStore;
    use crate::ejs::EjsSolver;

    async fn test_store(dir: &Path) -> OfflineStore {
        let http = reqwest::Client::new();
        let (art, _handle) = ArtCache::start(dir.join("art"), 10 * 1024 * 1024, 2, http.clone())
            .await
            .unwrap();
        let auth = AuthStore::load(dir.join("session.json"));
        let ejs = EjsSolver::new(&dir.join("ejs"));
        let streams = StreamResolver::new(http.clone(), auth, ejs);
        let (events_tx, _) = broadcast::channel(16);
        OfflineStore::new(
            &dir.join("offline"),
            100 * 1024 * 1024,
            2,
            http,
            streams,
            art,
            events_tx,
        )
    }

    fn seed_cached_track(store: &OfflineStore, vid: &str, pinned_direct: bool) -> PathBuf {
        let tracks_dir = store.inner.tracks_dir.clone();
        let file_name = format!("{vid}.webm");
        let path = tracks_dir.join(&file_name);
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
            bitrate: 135_000,
            duration_secs: 180.0,
            loudness_db: Some(-1.2),
            downloaded_at_ms: now_ms(),
            pinned_direct,
        };
        let mut guard = store.inner.state.try_lock().unwrap();
        guard.index.tracks.insert(vid.to_string(), entry);
        save_index(&store.inner.index_path, &guard.index).unwrap();
        path
    }

    #[tokio::test]
    async fn refcounted_unpin_and_gc_preserves_shared_tracks() {
        let tmp = std::env::temp_dir().join(format!("swampbox-offline-test-{}", now_ms()));
        let store = test_store(&tmp).await;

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
            save_index(&store.inner.index_path, &guard.index).unwrap();
        }

        // Unpinning collection removes `vid_onlycol`, keeps `vid_shared1` (still directly pinned).
        store.unpin_collection("liked").await.unwrap();
        assert!(p1.is_file());
        assert!(!p2.is_file());
        assert!(store.get_playable("vid_shared1").await.is_some());
        assert!(store.get_playable("vid_onlycol").await.is_none());

        // Unpinning `vid_shared1` now removes it too.
        store.unpin_track("vid_shared1").await.unwrap();
        assert!(!p1.is_file());
        assert!(store.get_playable("vid_shared1").await.is_none());

        let _ = fs::remove_dir_all(&tmp);
    }

    #[tokio::test]
    async fn get_playable_returns_file_url_and_prunes_missing() {
        let tmp = std::env::temp_dir().join(format!("swampbox-offline-play-{}", now_ms()));
        let store = test_store(&tmp).await;

        let path = seed_cached_track(&store, "vid_local01", true);
        let resolved = store.get_playable("vid_local01").await.expect("cached");
        assert!(resolved.url.starts_with("file://"));
        assert_eq!(resolved.itag, 251);
        assert_eq!(resolved.loudness_db, Some(-1.2));

        // Simulate external file deletion -> get_playable returns None and prunes entry.
        fs::remove_file(&path).unwrap();
        assert!(store.get_playable("vid_local01").await.is_none());
        assert!(!store.is_cached("vid_local01").await);

        let _ = fs::remove_dir_all(&tmp);
    }

    #[tokio::test]
    async fn clear_all_wipes_files_and_index() {
        let tmp = std::env::temp_dir().join(format!("swampbox-offline-clr-{}", now_ms()));
        let store = test_store(&tmp).await;

        let path = seed_cached_track(&store, "vid_clear01", true);
        assert!(path.is_file());

        let snap = store.clear_all().await.unwrap();
        assert!(!path.is_file());
        assert_eq!(snap["trackCount"], 0);
        assert_eq!(snap["totalBytes"], 0);

        let _ = fs::remove_dir_all(&tmp);
    }
}
