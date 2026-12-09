use std::collections::HashSet;
use std::time::{Duration, Instant};

use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::{LibrarySection, LikeStatus, SearchFilter, Track};
use swampbox_core::protocol::{OfflinePinArgs, OfflinePlayArgs, OfflineUnpinArgs};

use super::queue::shuffle_slice;
use super::{EngineController, now_ms};
use crate::offline::PinnedCollection;
use crate::parse;

const LIBRARY_PAGING_BUDGET: Duration = Duration::from_secs(30);

impl EngineController {
    pub(super) async fn require_signed_in(&self, msg: &str) -> Result<()> {
        if !self.auth.is_signed_in().await {
            return Err(SwampboxError::new(ErrorCode::NotSignedIn, msg));
        }
        Ok(())
    }

    pub(super) async fn handle_search(
        &self,
        q: &str,
        filter: Option<SearchFilter>,
        continuation: Option<&str>,
    ) -> Result<Value> {
        let mut body = serde_json::Map::new();
        if let Some(c) = continuation {
            body.insert("continuation".into(), Value::String(c.to_string()));
        } else {
            body.insert("query".into(), Value::String(q.to_string()));
        }
        if let Some(f) = filter {
            body.insert(
                "params".into(),
                Value::String(parse::search_filter_params(f).to_string()),
            );
        }
        let data = self
            .innertube
            .call("search", Value::Object(body), 20)
            .await?;
        Ok(parse::parse_search(&data, filter.is_some()))
    }

    pub(super) async fn handle_suggest(&self, q: &str) -> Result<Value> {
        let data = self
            .innertube
            .call("music/get_search_suggestions", json!({ "input": q }), 8)
            .await?;
        Ok(json!({ "suggestions": parse::parse_suggestions(&data) }))
    }

    pub(super) async fn handle_browse(
        &self,
        id: &str,
        continuation: Option<&str>,
    ) -> Result<Value> {
        let body = continuation.map_or_else(
            || json!({ "browseId": id }),
            |c| json!({ "continuation": c }),
        );
        let data = self.innertube.call("browse", body, 20).await?;
        Ok(parse::parse_browse(id, &data))
    }

    pub(super) async fn handle_home(&self) -> Result<Value> {
        let data = self
            .innertube
            .call("browse", json!({ "browseId": "FEmusic_home" }), 20)
            .await?;
        Ok(parse::parse_browse("FEmusic_home", &data))
    }

    pub(super) async fn handle_library(&self, section: LibrarySection) -> Result<Value> {
        self.require_signed_in("sign in to access library").await?;
        let id = parse::library_browse_id(section);
        let data = self
            .innertube
            .call("browse", json!({ "browseId": id }), 15)
            .await?;
        let mut out = parse::parse_browse(id, &data);

        if let Some(secs) = out.get_mut("sections").and_then(Value::as_array_mut) {
            let mut seen = HashSet::new();
            for sec in secs.iter() {
                if let Some(arr) = sec.get("items").and_then(Value::as_array) {
                    for it in arr {
                        if let Some(k) = item_dedupe_key(it) {
                            seen.insert(k);
                        }
                    }
                }
            }
            let mut token = parse::grid_token(&data);
            let deadline = Instant::now() + LIBRARY_PAGING_BUDGET;
            for _ in 0..50 {
                if token.is_empty() || Instant::now() >= deadline {
                    break;
                }
                let Ok(more) = self
                    .innertube
                    .call("browse", json!({ "continuation": token }), 12)
                    .await
                else {
                    break;
                };
                let (page_items, next_tok) = parse::grid_page(&more, 240);
                let fresh: Vec<Value> = page_items
                    .into_iter()
                    .filter(|it| item_dedupe_key(it).is_some_and(|k| seen.insert(k)))
                    .collect();
                if fresh.is_empty() {
                    break;
                }
                if secs.is_empty() {
                    secs.push(json!({ "title": "", "items": [], "more": null }));
                }
                if let Some(last) = secs
                    .last_mut()
                    .and_then(|s| s.get_mut("items"))
                    .and_then(Value::as_array_mut)
                {
                    last.extend(fresh);
                }
                token = next_tok;
            }
        }
        if section == LibrarySection::Songs
            && let Some(tracks) = out.get("tracks").and_then(Value::as_array)
        {
            let mut pb = self.playback.write().await;
            for t in tracks {
                if let Some(vid) = t.get("videoId").and_then(Value::as_str)
                    && !vid.is_empty()
                {
                    pb.like_cache.insert(vid.to_string(), "LIKE".to_string());
                }
            }
        }
        Ok(out)
    }

    pub(super) async fn cache_track_likes(&self, tracks: &[Track]) {
        let mut pb = self.playback.write().await;
        for t in tracks {
            if !t.video_id.is_empty()
                && let Some(ls) = t.like_status.as_deref()
                && !ls.is_empty()
            {
                pb.like_cache.insert(t.video_id.clone(), ls.to_string());
            }
        }
    }

    pub(super) fn spawn_like_status_refresh(&self, video_id: String) {
        if video_id.is_empty() {
            return;
        }
        let this = self.clone();
        tokio::spawn(async move {
            if !this.account_snap.read().await.signed_in {
                return;
            }
            if this
                .playback
                .read()
                .await
                .like_cache
                .contains_key(&video_id)
            {
                return;
            }
            let Ok(data) = this
                .innertube
                .call(
                    "next",
                    json!({ "videoId": video_id, "isAudioOnly": true }),
                    10,
                )
                .await
            else {
                return;
            };
            let watch = parse::parse_watch_info(&data);
            this.cache_track_likes(&watch.queue).await;
            let status = watch
                .queue
                .iter()
                .find(|t| t.video_id == video_id)
                .and_then(|t| t.like_status.clone())
                .filter(|ls| !ls.is_empty())
                .or_else(|| (!watch.like_status.is_empty()).then_some(watch.like_status));
            if let Some(ls) = status {
                this.playback
                    .write()
                    .await
                    .like_cache
                    .insert(video_id.clone(), ls);
                if this.current_video_id().await.as_deref() == Some(video_id.as_str()) {
                    this.broadcast_player().await;
                }
            }
        });
    }

    pub(super) async fn handle_like(&self, vid: &str, status: LikeStatus) -> Result<Value> {
        self.require_signed_in("sign in required").await?;
        let (ep, status_str) = match status {
            LikeStatus::Like => ("like/like", "LIKE"),
            LikeStatus::Dislike => ("like/dislike", "DISLIKE"),
            LikeStatus::Indifferent => ("like/removelike", "INDIFFERENT"),
        };
        self.innertube
            .call(ep, json!({ "target": { "videoId": vid } }), 10)
            .await?;
        self.playback
            .write()
            .await
            .like_cache
            .insert(vid.to_string(), status_str.to_string());
        self.broadcast_player().await;
        Ok(json!({ "like": status_str }))
    }

    pub(super) async fn handle_lyrics(&self, vid: &str) -> Result<Value> {
        let next = self
            .innertube
            .call("next", json!({ "videoId": vid, "isAudioOnly": true }), 20)
            .await?;
        let info = parse::parse_watch_info(&next);
        if info.lyrics_id.is_empty() {
            return Ok(json!({ "kind": "none", "lines": [], "text": "", "source": "" }));
        }
        if let Ok(timed) = self
            .innertube
            .call_mobile("browse", json!({ "browseId": info.lyrics_id }), 20)
            .await
        {
            let parsed = parse::parse_lyrics(Some(&timed), None);
            if parsed.get("kind").and_then(Value::as_str) == Some("timed") {
                return Ok(parsed);
            }
        }
        let plain = self
            .innertube
            .call("browse", json!({ "browseId": info.lyrics_id }), 20)
            .await?;
        Ok(parse::parse_lyrics(None, Some(&plain)))
    }

    pub(super) async fn handle_playlist_create(
        &self,
        title: &str,
        video_ids: &[String],
    ) -> Result<Value> {
        self.require_signed_in("sign in required").await?;
        let mut body = json!({ "title": title, "privacyStatus": "PRIVATE" });
        if !video_ids.is_empty() {
            body["videoIds"] = json!(video_ids);
        }
        let res = self.innertube.call("playlist/create", body, 15).await?;
        let pid = res
            .get("playlistId")
            .and_then(Value::as_str)
            .ok_or_else(|| SwampboxError::new(ErrorCode::PageError, "playlist creation failed"))?;
        Ok(json!({ "playlistId": pid }))
    }

    pub(super) async fn handle_playlist_options(&self, vid: &str) -> Result<Value> {
        self.require_signed_in("sign in required").await?;
        let res = self
            .innertube
            .call(
                "playlist/get_add_to_playlist",
                json!({ "videoIds": [vid], "excludeWatchLater": false }),
                15,
            )
            .await?;
        Ok(parse::parse_add_to_playlist(&res))
    }

    pub(super) async fn handle_playlist_add(
        &self,
        pid: &str,
        vid: &str,
        force: bool,
    ) -> Result<Value> {
        self.require_signed_in("sign in required").await?;
        let res = self
            .innertube
            .call(
                "browse/edit_playlist",
                json!({
                    "playlistId": pid,
                    "actions": [{
                        "action": "ACTION_ADD_VIDEO",
                        "addedVideoId": vid,
                        "dedupeOption": if force { "DEDUPE_OPTION_SKIP" } else { "DEDUPE_OPTION_CHECK" },
                    }]
                }),
                15,
            )
            .await?;
        match parse::parse_playlist_edit_result(&res) {
            "added" => Ok(json!({ "added": true })),
            "duplicate" => Ok(json!({ "added": false, "duplicate": true })),
            _ => Err(SwampboxError::new(
                ErrorCode::PageError,
                "could not add track to playlist",
            )),
        }
    }

    pub(super) async fn handle_account_info(&self) -> Result<Value> {
        self.require_signed_in("sign in required").await?;
        let res = self
            .innertube
            .call("account/account_menu", json!({}), 10)
            .await?;
        Ok(parse::parse_account_info(&res))
    }

    pub(super) async fn handle_offline_pin(&self, args: OfflinePinArgs) -> Result<Value> {
        if let Some(collection_id) = args.collection_id {
            let mut kind = args.kind.unwrap_or_else(|| {
                if collection_id == "liked" || collection_id == "LM" {
                    "liked".to_string()
                } else {
                    "playlist".to_string()
                }
            });
            let mut title = args.title.unwrap_or_default();
            let mut subtitle = args.subtitle.unwrap_or_default();
            let mut thumb = args.thumb.unwrap_or_default();
            let mut playlist_id = args.playlist_id.unwrap_or_default();
            let mut tracks = args.tracks;

            if tracks.is_empty() {
                if collection_id == "liked" || kind == "liked" {
                    let lib = self.handle_library(LibrarySection::Songs).await?;
                    if let Some(arr) = lib.get("tracks").and_then(Value::as_array) {
                        for item in arr {
                            if let Some(t) = Track::from_value(item.clone()) {
                                tracks.push(t);
                            }
                        }
                    }
                    if title.is_empty() {
                        title = "Liked Songs".to_string();
                    }
                    if playlist_id.is_empty() {
                        playlist_id = "LM".to_string();
                    }
                    kind = "liked".to_string();
                } else {
                    let first = self.handle_browse(&collection_id, None).await?;
                    if title.is_empty()
                        && let Some(t) = first.get("title").and_then(Value::as_str)
                    {
                        title = t.to_string();
                    }
                    if subtitle.is_empty()
                        && let Some(s) = first
                            .get("author")
                            .or_else(|| first.get("subtitle"))
                            .and_then(Value::as_str)
                    {
                        subtitle = s.to_string();
                    }
                    if thumb.is_empty()
                        && let Some(u) = first.get("thumb").and_then(Value::as_str)
                    {
                        thumb = u.to_string();
                    }
                    if playlist_id.is_empty()
                        && let Some(pid) = first.get("playlistId").and_then(Value::as_str)
                    {
                        playlist_id = pid.to_string();
                    }
                    if let Some(k) = first.get("kind").and_then(Value::as_str)
                        && !k.is_empty()
                    {
                        kind = k.to_string();
                    }
                    if let Some(arr) = first.get("tracks").and_then(Value::as_array) {
                        for item in arr {
                            if let Some(t) = Track::from_value(item.clone()) {
                                tracks.push(t);
                            }
                        }
                    }
                    let mut cont = first
                        .get("continuation")
                        .and_then(Value::as_str)
                        .unwrap_or("")
                        .to_string();
                    let deadline = Instant::now() + Duration::from_secs(20);
                    for _ in 0..20 {
                        if cont.is_empty() || Instant::now() >= deadline {
                            break;
                        }
                        let Ok(more) = self.handle_browse(&collection_id, Some(&cont)).await else {
                            break;
                        };
                        let before = tracks.len();
                        if let Some(arr) = more.get("tracks").and_then(Value::as_array) {
                            for item in arr {
                                if let Some(t) = Track::from_value(item.clone()) {
                                    tracks.push(t);
                                }
                            }
                        }
                        if tracks.len() == before {
                            break;
                        }
                        cont = more
                            .get("continuation")
                            .and_then(Value::as_str)
                            .unwrap_or("")
                            .to_string();
                    }
                }
            }

            if tracks.is_empty() {
                return Err(SwampboxError::new(
                    ErrorCode::PageError,
                    "no tracks found to cache offline",
                ));
            }
            if title.is_empty() {
                title = collection_id.clone();
            }

            let col = PinnedCollection {
                id: collection_id,
                kind,
                title,
                subtitle,
                thumb,
                playlist_id,
                track_ids: Vec::new(),
                pinned_at_ms: now_ms(),
            };
            return self.offline.pin_collection(col, tracks).await;
        }

        if let Some(vid) = args.video_id {
            let track = if let Some(t) = args.track {
                t
            } else {
                let from_q = self
                    .queue
                    .read()
                    .await
                    .items
                    .iter()
                    .find(|t| t.video_id == vid)
                    .cloned();
                from_q.unwrap_or_else(|| Track::minimal(&vid, "", ""))
            };
            return self.offline.pin_track(track).await;
        }

        Err(SwampboxError::bad_args(
            "offline.pin requires videoId or collectionId",
        ))
    }

    pub(super) async fn handle_offline_unpin(&self, args: OfflineUnpinArgs) -> Result<Value> {
        if let Some(cid) = args.collection_id {
            return self.offline.unpin_collection(&cid).await;
        }
        if let Some(vid) = args.video_id {
            return self.offline.unpin_track(&vid).await;
        }
        Err(SwampboxError::bad_args(
            "offline.unpin requires videoId or collectionId",
        ))
    }

    pub(super) async fn handle_offline_play(&self, args: OfflinePlayArgs) -> Result<Value> {
        let mut tracks = self
            .offline
            .tracks_for_playback(args.collection_id.as_deref())
            .await;
        if tracks.is_empty() {
            return Err(SwampboxError::new(
                ErrorCode::PageError,
                "no offline tracks cached",
            ));
        }

        let target_vid = args.video_id.as_deref().unwrap_or("");
        if args.shuffle && tracks.len() > 1 {
            if !target_vid.is_empty()
                && let Some(pos) = tracks.iter().position(|t| t.video_id == target_vid)
            {
                tracks.swap(0, pos);
                shuffle_slice(&mut tracks[1..], now_ms());
            } else {
                shuffle_slice(&mut tracks, now_ms());
            }
        }

        let start_idx = if target_vid.is_empty() {
            0
        } else {
            tracks
                .iter()
                .position(|t| t.video_id == target_vid)
                .unwrap_or(0)
        };

        {
            let mut q = self.queue.write().await;
            q.items = tracks;
            q.index = start_idx as i64;
            q.continuation.clear();
            q.playlist_id = args.collection_id.unwrap_or_else(|| "offline".to_string());
            q.version += 1;
        }
        self.playback.write().await.shuffled = args.shuffle;
        self.play_index(start_idx).await?;
        Ok(self.build_player_json().await)
    }
}

fn item_dedupe_key(it: &Value) -> Option<String> {
    for field in ["videoId", "browseId", "playlistId"] {
        if let Some(s) = it.get(field).and_then(Value::as_str)
            && !s.is_empty()
        {
            return Some(s.to_string());
        }
    }
    None
}
