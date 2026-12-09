use std::collections::HashSet;
use std::time::{Duration, Instant};

use serde_json::{Value, json};
use swampbox_core::error::{ErrorCode, Result, SwampboxError};
use swampbox_core::model::{LibrarySection, LikeStatus, SearchFilter, Track};
use swampbox_core::now_ms;
use swampbox_core::protocol::{
    JsonObj, opt_bool, opt_id, opt_str, validate_browse_id, validate_list_id, validate_video_id,
};

use super::EngineController;
use super::queue::shuffle_slice;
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

    pub(super) async fn handle_offline_pin(&self, obj: &JsonObj) -> Result<Value> {
        let video_id = opt_id(obj, "videoId", validate_video_id)?;
        let collection_id = opt_id(obj, "collectionId", validate_browse_id)?;
        if let Some(collection_id) = collection_id {
            let mut kind = opt_str(obj, "kind", 32)?.unwrap_or_else(|| {
                if collection_id == "liked" || collection_id == "LM" {
                    "liked".to_string()
                } else {
                    "playlist".to_string()
                }
            });
            let mut title = opt_str(obj, "title", 256)?.unwrap_or_default();
            let mut subtitle = opt_str(obj, "subtitle", 256)?.unwrap_or_default();
            let mut thumb = opt_str(obj, "thumb", 2048)?.unwrap_or_default();
            let mut playlist_id = opt_id(obj, "playlistId", validate_list_id)?.unwrap_or_default();
            let mut tracks = Vec::new();
            if let Some(arr) = obj.get("tracks").and_then(Value::as_array) {
                if arr.len() > 2000 {
                    return Err(SwampboxError::bad_args("too many tracks"));
                }
                tracks.extend(arr.iter().cloned().filter_map(Track::from_value));
            }

            if tracks.is_empty() {
                if collection_id == "liked" || kind == "liked" {
                    let lib = self.handle_library(LibrarySection::Songs).await?;
                    extend_tracks_from(&mut tracks, &lib);
                    fill_if_empty(&mut title, Some("Liked Songs"));
                    fill_if_empty(&mut playlist_id, Some("LM"));
                    kind = "liked".to_string();
                } else {
                    let first = self.handle_browse(&collection_id, None).await?;
                    fill_if_empty(&mut title, first.get("title").and_then(Value::as_str));
                    fill_if_empty(
                        &mut subtitle,
                        first
                            .get("author")
                            .or_else(|| first.get("subtitle"))
                            .and_then(Value::as_str),
                    );
                    fill_if_empty(&mut thumb, first.get("thumb").and_then(Value::as_str));
                    fill_if_empty(
                        &mut playlist_id,
                        first.get("playlistId").and_then(Value::as_str),
                    );
                    if let Some(k) = first.get("kind").and_then(Value::as_str)
                        && !k.is_empty()
                    {
                        kind = k.to_string();
                    }
                    extend_tracks_from(&mut tracks, &first);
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
                        extend_tracks_from(&mut tracks, &more);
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

        if let Some(vid) = video_id {
            let track = obj
                .get("track")
                .filter(|v| !v.is_null())
                .cloned()
                .and_then(Track::from_value);
            let track = if let Some(t) = track {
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

    pub(super) async fn handle_offline_unpin(&self, obj: &JsonObj) -> Result<Value> {
        if let Some(cid) = opt_id(obj, "collectionId", validate_browse_id)? {
            return self.offline.unpin_collection(&cid).await;
        }
        if let Some(vid) = opt_id(obj, "videoId", validate_video_id)? {
            return self.offline.unpin_track(&vid).await;
        }
        Err(SwampboxError::bad_args(
            "offline.unpin requires videoId or collectionId",
        ))
    }

    pub(super) async fn handle_offline_play(&self, obj: &JsonObj) -> Result<Value> {
        let collection_id = opt_id(obj, "collectionId", validate_browse_id)?;
        let video_id = opt_id(obj, "videoId", validate_video_id)?;
        let shuffle = opt_bool(obj, "shuffle")?.unwrap_or(false);
        let mut tracks = self
            .offline
            .tracks_for_playback(collection_id.as_deref())
            .await;
        if tracks.is_empty() {
            return Err(SwampboxError::new(
                ErrorCode::PageError,
                "no offline tracks cached",
            ));
        }

        let target_vid = video_id.as_deref().unwrap_or("");
        if shuffle && tracks.len() > 1 {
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
            q.playlist_id = collection_id.unwrap_or_else(|| "offline".to_string());
            q.version += 1;
        }
        self.playback.write().await.shuffled = shuffle;
        self.play_index(start_idx).await?;
        Ok(self.build_player_json().await)
    }
}

fn fill_if_empty(dst: &mut String, val: Option<&str>) {
    if dst.is_empty()
        && let Some(v) = val
        && !v.is_empty()
    {
        *dst = v.to_string();
    }
}

fn extend_tracks_from(out: &mut Vec<Track>, val: &Value) {
    if let Some(arr) = val.get("tracks").and_then(Value::as_array) {
        out.extend(arr.iter().cloned().filter_map(Track::from_value));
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
