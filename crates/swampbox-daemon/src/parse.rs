use std::collections::HashSet;

use serde_json::{Value, json};
use swampbox_core::model::{AccountChannel, LibrarySection, SearchFilter, Track};

pub fn search_filter_params(filter: SearchFilter) -> &'static str {
    match filter {
        SearchFilter::Songs => "EgWKAQIIAWoKEAkQBRAKEAMQBA==",
        SearchFilter::Videos => "EgWKAQIQAWoKEAkQBRAKEAMQBA==",
        SearchFilter::Albums => "EgWKAQIYAWoKEAkQBRAKEAMQBA==",
        SearchFilter::Artists => "EgWKAQIgAWoKEAkQBRAKEAMQBA==",
        SearchFilter::Playlists => "EgeKAQQoAEABagoQAxAEEAoQCRAF",
    }
}

pub fn library_browse_id(section: LibrarySection) -> &'static str {
    match section {
        LibrarySection::Playlists => "FEmusic_liked_playlists",
        LibrarySection::Songs => "VLLM",
        LibrarySection::Albums => "FEmusic_liked_albums",
        LibrarySection::Artists => "FEmusic_library_corpus_track_artists",
        LibrarySection::History => "FEmusic_history",
    }
}

pub fn is_radio_id(id: &str) -> bool {
    id.starts_with("RD")
}

fn s<'a>(v: &'a Value, key: &str) -> &'a str {
    v.get(key).and_then(Value::as_str).unwrap_or("")
}

fn arr<'a>(v: Option<&'a Value>, key: &str) -> &'a [Value] {
    v.and_then(|o| o.get(key))
        .and_then(Value::as_array)
        .map_or(&[], Vec::as_slice)
}

fn dig<'a>(mut cur: &'a Value, path: &[&str]) -> Option<&'a Value> {
    for key in path {
        cur = cur.get(*key)?;
    }
    Some(cur)
}

pub fn text(node: Option<&Value>) -> String {
    let Some(node) = node else {
        return String::new();
    };
    if let Some(v) = node
        .as_str()
        .or_else(|| node.get("simpleText").and_then(Value::as_str))
        .or_else(|| node.get("content").and_then(Value::as_str))
    {
        return v.to_string();
    }
    arr(Some(node), "runs")
        .iter()
        .filter_map(|r| r.get("text").and_then(Value::as_str))
        .collect()
}

fn runs(node: Option<&Value>) -> &[Value] {
    arr(node, "runs")
}

pub fn collect<'a>(obj: &'a Value, key: &str) -> Vec<&'a Value> {
    fn rec<'a>(obj: &'a Value, key: &str, out: &mut Vec<&'a Value>, depth: usize) {
        if depth > 18 {
            return;
        }
        match obj {
            Value::Array(a) => a.iter().for_each(|it| rec(it, key, out, depth + 1)),
            Value::Object(map) => {
                if let Some(v) = map.get(key)
                    && !v.is_null()
                {
                    out.push(v);
                }
                for val in map.values() {
                    if val.is_object() || val.is_array() {
                        rec(val, key, out, depth + 1);
                    }
                }
            }
            _ => {}
        }
    }
    let mut out = Vec::new();
    rec(obj, key, &mut out, 0);
    out
}

fn first<'a>(obj: &'a Value, key: &str) -> Option<&'a Value> {
    fn rec<'a>(obj: &'a Value, key: &str, depth: usize) -> Option<&'a Value> {
        if depth > 18 {
            return None;
        }
        match obj {
            Value::Array(a) => a.iter().find_map(|it| rec(it, key, depth + 1)),
            Value::Object(map) => {
                if let Some(v) = map.get(key)
                    && !v.is_null()
                {
                    return Some(v);
                }
                map.values()
                    .filter(|v| v.is_object() || v.is_array())
                    .find_map(|v| rec(v, key, depth + 1))
            }
            _ => None,
        }
    }
    rec(obj, key, 0)
}

fn page_type(be: &Value) -> &str {
    dig(
        be,
        &[
            "browseEndpointContextSupportedConfigs",
            "browseEndpointContextMusicConfig",
            "pageType",
        ],
    )
    .and_then(Value::as_str)
    .unwrap_or("")
}

fn video_type(we: Option<&Value>) -> &str {
    we.and_then(|w| {
        dig(
            w,
            &[
                "watchEndpointMusicSupportedConfigs",
                "watchEndpointMusicConfig",
                "musicVideoType",
            ],
        )
    })
    .and_then(Value::as_str)
    .unwrap_or("")
}

fn kind_of_page(pt: &str) -> &'static str {
    match pt {
        "MUSIC_PAGE_TYPE_ALBUM" => "album",
        "MUSIC_PAGE_TYPE_ARTIST" | "MUSIC_PAGE_TYPE_USER_CHANNEL" => "artist",
        "MUSIC_PAGE_TYPE_PLAYLIST" => "playlist",
        "MUSIC_PAGE_TYPE_PODCAST_SHOW_DETAIL_PAGE" => "podcast",
        _ => "",
    }
}

fn kind_of_video(vt: &str) -> &'static str {
    match vt {
        "MUSIC_VIDEO_TYPE_OMV" | "MUSIC_VIDEO_TYPE_UGC" => "video",
        "MUSIC_VIDEO_TYPE_PODCAST_EPISODE" => "episode",
        _ => "song",
    }
}

pub fn sized_image(raw_url: &str, px: u32) -> String {
    if raw_url.is_empty()
        || !(raw_url.contains("googleusercontent.com") || raw_url.contains("ggpht.com"))
    {
        return raw_url.to_string();
    }
    if let Some(pos) = raw_url.find("=w") {
        let rest = &raw_url[pos + 2..];
        let dw = rest.bytes().take_while(u8::is_ascii_digit).count();
        if dw > 0 && rest[dw..].starts_with("-h") {
            let dh = rest[dw + 2..]
                .bytes()
                .take_while(u8::is_ascii_digit)
                .count();
            if dh > 0 {
                let tail = pos + 2 + dw + 2 + dh;
                let end = raw_url[tail..]
                    .find('&')
                    .map_or(raw_url.len(), |i| tail + i);
                return format!("{}=w{px}-h{px}-l90-rj{}", &raw_url[..pos], &raw_url[end..]);
            }
        }
    }
    if let Some(pos) = raw_url.find("=s") {
        let d = raw_url[pos + 2..]
            .bytes()
            .take_while(u8::is_ascii_digit)
            .count();
        if d > 0 {
            let tail = pos + 2 + d;
            let end = raw_url[tail..]
                .find('&')
                .map_or(raw_url.len(), |i| tail + i);
            return format!(
                "{}=s{px}-c-k-c0x00ffffff-no-rj{}",
                &raw_url[..pos],
                &raw_url[end..]
            );
        }
    }
    raw_url.to_string()
}

pub fn best_thumb(thumbs: &[Value], px: u32) -> String {
    let mut best_ge: Option<(&str, u32)> = None;
    let mut largest: Option<(&str, u32)> = None;
    for t in thumbs {
        let url = s(t, "url");
        if url.is_empty() {
            continue;
        }
        let w = t.get("width").and_then(Value::as_u64).unwrap_or(0) as u32;
        if w >= px && best_ge.is_none_or(|(_, bw)| w < bw) {
            best_ge = Some((url, w));
        }
        if largest.is_none_or(|(_, lw)| w >= lw) {
            largest = Some((url, w));
        }
    }
    let Some((chosen, _)) = best_ge.or(largest) else {
        return String::new();
    };
    sized_image(chosen, px)
}

fn thumbs_of(holder: Option<&Value>) -> &[Value] {
    let Some(h) = holder else {
        return &[];
    };
    dig(h, &["musicThumbnailRenderer", "thumbnail", "thumbnails"])
        .or_else(|| {
            dig(
                h,
                &["croppedSquareThumbnailRenderer", "thumbnail", "thumbnails"],
            )
        })
        .or_else(|| h.get("thumbnails"))
        .and_then(Value::as_array)
        .map_or(&[], Vec::as_slice)
}

pub fn parse_seconds(raw: &str) -> u64 {
    let mut count = 0usize;
    let mut acc = 0u64;
    for p in raw.trim().split(':') {
        if count >= 3
            || p.is_empty()
            || (count > 0 && p.len() != 2)
            || !p.bytes().all(|b| b.is_ascii_digit())
        {
            return 0;
        }
        let Ok(v) = p.parse::<u64>() else {
            return 0;
        };
        acc = acc * 60 + v;
        count += 1;
    }
    if count >= 2 { acc } else { 0 }
}

fn segments(run_list: &[Value]) -> Vec<Vec<&Value>> {
    let mut out = Vec::new();
    let mut cur = Vec::new();
    for r in run_list {
        let t = s(r, "text").trim();
        if t == "•" || t == "·" {
            if !cur.is_empty() {
                out.push(std::mem::take(&mut cur));
            }
        } else {
            cur.push(r);
        }
    }
    if !cur.is_empty() {
        out.push(cur);
    }
    out
}

fn seg_text(seg: &[&Value]) -> String {
    seg.iter()
        .filter_map(|r| r.get("text").and_then(Value::as_str))
        .collect::<String>()
        .trim()
        .to_string()
}

fn join_segments(run_list: &[Value]) -> String {
    segments(run_list)
        .iter()
        .map(|seg| seg_text(seg))
        .filter(|s| !s.is_empty())
        .collect::<Vec<_>>()
        .join(" · ")
}

fn linked(run_list: &[Value], want_kind: &str) -> Vec<Value> {
    let mut out = Vec::new();
    let mut seen = HashSet::new();
    for r in run_list {
        let Some(be) = dig(r, &["navigationEndpoint", "browseEndpoint"]) else {
            continue;
        };
        let id = s(be, "browseId");
        let name = s(r, "text").trim();
        if id.is_empty()
            || name.is_empty()
            || kind_of_page(page_type(be)) != want_kind
            || !seen.insert(id.to_string())
        {
            continue;
        }
        out.push(json!({ "name": name, "id": id }));
    }
    out
}

fn first_watch_endpoint(obj: Option<&Value>) -> Option<&Value> {
    collect(obj?, "watchEndpoint")
        .into_iter()
        .find(|ep| !s(ep, "videoId").is_empty())
}

fn first_playlist_play(obj: Option<&Value>) -> Option<&Value> {
    let obj = obj?;
    let mut eps = collect(obj, "watchPlaylistEndpoint");
    eps.extend(collect(obj, "watchEndpoint"));
    let mut radio_fallback = None;
    for ep in eps {
        let pl = s(ep, "playlistId");
        if pl.is_empty() {
            continue;
        }
        if !is_radio_id(pl) {
            return Some(ep);
        }
        radio_fallback.get_or_insert(ep);
    }
    radio_fallback
}

pub fn resolve_playlist_id(kind: &str, browse_id: &str, play_ep: Option<&Value>) -> String {
    let pl = play_ep.map_or("", |e| s(e, "playlistId"));
    if !pl.is_empty() && !is_radio_id(pl) {
        return pl.to_string();
    }
    if kind == "playlist"
        && let Some(stripped) = browse_id.strip_prefix("VL")
    {
        return stripped.to_string();
    }
    pl.to_string()
}

fn endpoint_ref(ep: &Value) -> Option<Value> {
    let pl = s(ep, "playlistId");
    (!pl.is_empty()).then(|| {
        json!({
            "videoId": s(ep, "videoId"),
            "playlistId": pl,
            "params": s(ep, "params"),
        })
    })
}

fn find_radio_ref(container: Option<&Value>) -> Value {
    let Some(obj) = container else {
        return Value::Null;
    };
    for ep in collect(obj, "watchEndpoint") {
        if is_radio_id(s(ep, "playlistId")) {
            return endpoint_ref(ep).unwrap_or(Value::Null);
        }
    }
    for ep in collect(obj, "watchPlaylistEndpoint") {
        let pl = s(ep, "playlistId");
        if is_radio_id(pl) {
            return json!({ "playlistId": pl, "params": s(ep, "params") });
        }
    }
    Value::Null
}

fn make_browse_item(
    be: &Value,
    title: &str,
    sub_runs: &[Value],
    thumb: &str,
    play_ep: Option<&Value>,
) -> Option<Value> {
    let bid = s(be, "browseId");
    if bid.is_empty() {
        return None;
    }
    let pt = kind_of_page(page_type(be));
    let kind = if pt.is_empty() { "playlist" } else { pt };
    Some(json!({
        "kind": kind,
        "browseId": bid,
        "title": title,
        "subtitle": join_segments(sub_runs),
        "artists": linked(sub_runs, "artist"),
        "thumb": thumb,
        "playlistId": resolve_playlist_id(kind, bid, play_ep),
    }))
}

#[allow(clippy::too_many_arguments, clippy::needless_pass_by_value)]
fn make_track(
    we: Option<&Value>,
    video_id: &str,
    title: String,
    artists: Vec<Value>,
    album: Value,
    duration: u64,
    thumb: String,
    radio: Value,
) -> Value {
    json!({
        "kind": kind_of_video(video_type(we)),
        "videoId": video_id,
        "title": title,
        "artists": artists,
        "album": album,
        "duration": duration,
        "thumb": thumb,
        "playlistId": we.map_or("", |w| s(w, "playlistId")),
        "params": we.map_or("", |w| s(w, "params")),
        "radio": radio,
    })
}

fn fallback_first_artist(run_list: &[Value]) -> Vec<Value> {
    let mut artists = linked(run_list, "artist");
    if artists.is_empty()
        && let Some(first_seg) = segments(run_list)
            .iter()
            .map(|seg| seg_text(seg))
            .find(|t| !t.is_empty())
    {
        artists.push(json!({ "name": first_seg, "id": "" }));
    }
    artists
}

fn first_album(run_list: &[Value]) -> Value {
    linked(run_list, "album")
        .into_iter()
        .next()
        .unwrap_or(Value::Null)
}

pub fn list_item(r: &Value, thumb_px: u32, flat: bool) -> Option<Value> {
    let flex = r.get("flexColumns").and_then(Value::as_array)?;
    let cols: Vec<Option<&Value>> = flex
        .iter()
        .map(|c| dig(c, &["musicResponsiveListItemFlexColumnRenderer", "text"]))
        .collect();
    let title = text(cols.first().copied().flatten());
    if title.is_empty() {
        return None;
    }

    let mut rest = Vec::new();
    for col in cols.iter().skip(1) {
        let col_runs = runs(*col);
        if !rest.is_empty() && !col_runs.is_empty() {
            rest.push(json!({ "text": " • " }));
        }
        rest.extend_from_slice(col_runs);
    }

    let thumb = best_thumb(thumbs_of(r.get("thumbnail")), thumb_px);
    if let Some(be) = dig(r, &["navigationEndpoint", "browseEndpoint"])
        && let Some(item) = make_browse_item(
            be,
            &title,
            &rest,
            &thumb,
            first_playlist_play(r.get("overlay")).or_else(|| first_playlist_play(r.get("menu"))),
        )
    {
        return Some(item);
    }

    let we = first_watch_endpoint(cols.first().copied().flatten())
        .or_else(|| first_watch_endpoint(r.get("overlay")));
    let video_id = dig(r, &["playlistItemData", "videoId"])
        .and_then(Value::as_str)
        .filter(|v| !v.is_empty())
        .or_else(|| we.map(|w| s(w, "videoId")).filter(|v| !v.is_empty()))?;

    let mut artists = linked(&rest, "artist");
    let mut dur = arr(Some(r), "fixedColumns")
        .iter()
        .map(|fc| {
            parse_seconds(&text(dig(
                fc,
                &["musicResponsiveListItemFixedColumnRenderer", "text"],
            )))
        })
        .find(|&d| d > 0)
        .unwrap_or(0);
    if dur == 0 {
        dur = segments(&rest)
            .iter()
            .map(|seg| parse_seconds(&seg_text(seg)))
            .find(|&d| d > 0)
            .unwrap_or(0);
    }

    if artists.is_empty() {
        let line = segments(runs(cols.get(1).copied().flatten()));
        let start = usize::from(flat && line.len() > 1);
        for seg in line.iter().skip(start) {
            let txt = seg_text(seg);
            if !txt.is_empty()
                && parse_seconds(&txt) == 0
                && !txt.bytes().any(|b| b.is_ascii_digit())
            {
                artists.push(json!({ "name": txt, "id": "" }));
                break;
            }
        }
    }

    Some(make_track(
        we,
        video_id,
        title,
        artists,
        first_album(&rest),
        dur,
        thumb,
        find_radio_ref(r.get("menu")),
    ))
}

pub fn two_row(r: &Value, thumb_px: u32) -> Option<Value> {
    let title = text(r.get("title"));
    if title.is_empty() {
        return None;
    }
    let sub_runs = runs(r.get("subtitle"));
    let thumb = best_thumb(thumbs_of(r.get("thumbnailRenderer")), thumb_px);
    let nav = r.get("navigationEndpoint");

    if let Some(be) = nav.and_then(|n| n.get("browseEndpoint"))
        && let Some(item) = make_browse_item(
            be,
            &title,
            sub_runs,
            &thumb,
            first_playlist_play(r.get("thumbnailOverlay"))
                .or_else(|| first_playlist_play(r.get("menu"))),
        )
    {
        return Some(item);
    }

    let we = nav
        .and_then(|n| n.get("watchEndpoint"))
        .or_else(|| first_watch_endpoint(r.get("thumbnailOverlay")));
    if let Some(we) = we {
        let vid = s(we, "videoId");
        if !vid.is_empty() {
            return Some(make_track(
                Some(we),
                vid,
                title,
                fallback_first_artist(sub_runs),
                first_album(sub_runs),
                0,
                thumb,
                Value::Null,
            ));
        }
    }

    if let Some(wpe) = nav.and_then(|n| n.get("watchPlaylistEndpoint")) {
        let pl = s(wpe, "playlistId");
        if !pl.is_empty() {
            return Some(json!({
                "kind": "playlist",
                "browseId": format!("VL{pl}"),
                "title": title,
                "subtitle": join_segments(sub_runs),
                "artists": [],
                "thumb": thumb,
                "playlistId": pl,
            }));
        }
    }
    None
}

pub fn panel_video(raw: &Value, thumb_px: u32) -> Option<Value> {
    let r = raw
        .get("playlistPanelVideoRenderer")
        .or_else(|| {
            dig(
                raw,
                &[
                    "playlistPanelVideoWrapperRenderer",
                    "primaryRenderer",
                    "playlistPanelVideoRenderer",
                ],
            )
        })
        .or_else(|| raw.get("videoId").map(|_| raw))?;
    let vid = s(r, "videoId");
    if vid.is_empty() {
        return None;
    }

    let long_by = runs(r.get("longBylineText"));
    let by = if long_by.is_empty() {
        runs(r.get("shortBylineText"))
    } else {
        long_by
    };
    let we = dig(r, &["navigationEndpoint", "watchEndpoint"]);
    let mut track = make_track(
        we,
        vid,
        text(r.get("title")),
        fallback_first_artist(by),
        first_album(by),
        parse_seconds(&text(r.get("lengthText"))),
        best_thumb(thumbs_of(r.get("thumbnail")), thumb_px),
        Value::Null,
    );
    if let Some(ls) = extract_like_status(r) {
        track["likeStatus"] = Value::String(ls);
    }
    Some(track)
}

pub fn extract_like_status(node: &Value) -> Option<String> {
    first(node, "likeButtonRenderer")
        .map(|l| s(l, "likeStatus"))
        .filter(|v| matches!(*v, "LIKE" | "DISLIKE" | "INDIFFERENT"))
        .or_else(|| {
            first(node, "likeStatus")
                .and_then(Value::as_str)
                .filter(|v| matches!(*v, "LIKE" | "DISLIKE" | "INDIFFERENT"))
        })
        .map(str::to_string)
}

pub fn items(raw_list: &[Value], thumb_px: u32, flat: bool) -> Vec<Value> {
    raw_list
        .iter()
        .filter_map(|row| {
            if let Some(r) = row.get("musicResponsiveListItemRenderer") {
                list_item(r, thumb_px, flat)
            } else if let Some(r) = row.get("musicTwoRowItemRenderer") {
                two_row(r, thumb_px)
            } else if row.get("playlistPanelVideoRenderer").is_some()
                || row.get("playlistPanelVideoWrapperRenderer").is_some()
            {
                panel_video(row, thumb_px)
            } else {
                None
            }
        })
        .collect()
}

pub fn continuation_of(obj: &Value) -> String {
    first(obj, "nextContinuationData")
        .map(|v| s(v, "continuation"))
        .filter(|c| !c.is_empty())
        .or_else(|| {
            first(obj, "continuationCommand")
                .map(|v| s(v, "token"))
                .filter(|t| !t.is_empty())
        })
        .unwrap_or("")
        .to_string()
}

pub fn grid_token(data: &Value) -> String {
    collect(data, "gridRenderer")
        .into_iter()
        .map(continuation_of)
        .find(|t| !t.is_empty())
        .unwrap_or_else(|| continuation_of(data))
}

pub fn grid_page(data: &Value, thumb_px: u32) -> (Vec<Value>, String) {
    let g = dig(data, &["continuationContents", "gridContinuation"])
        .or_else(|| dig(data, &["continuationContents", "sectionListContinuation"]));
    let raw = g
        .and_then(|v| v.get("contents").or_else(|| v.get("items")))
        .and_then(Value::as_array)
        .map_or(&[][..], Vec::as_slice);
    let cont = g
        .map(continuation_of)
        .filter(|c| !c.is_empty())
        .unwrap_or_else(|| continuation_of(data));
    (items(raw, thumb_px, false), cont)
}

fn top_card(card: &Value) -> Option<Value> {
    let sub = runs(card.get("subtitle"));
    let thumb = best_thumb(thumbs_of(card.get("thumbnail")), 240);
    let nav = card
        .get("onTap")
        .or_else(|| card.pointer("/title/runs/0/navigationEndpoint"));

    if let Some(be) = nav.and_then(|n| n.get("browseEndpoint"))
        && let Some(item) = make_browse_item(
            be,
            &text(card.get("title")),
            sub,
            &thumb,
            first_playlist_play(card.get("buttons")),
        )
    {
        return Some(item);
    }
    let we = nav
        .and_then(|n| n.get("watchEndpoint"))
        .or_else(|| first_watch_endpoint(card.get("buttons")))?;
    let vid = s(we, "videoId");
    (!vid.is_empty()).then(|| {
        make_track(
            Some(we),
            vid,
            text(card.get("title")),
            linked(sub, "artist"),
            first_album(sub),
            0,
            thumb,
            Value::Null,
        )
    })
}

pub fn parse_search(data: &Value, has_filter: bool) -> Value {
    let mut top = Value::Null;
    let (mut songs, mut videos, mut albums, mut artists, mut playlists, mut all) = (
        Vec::new(),
        Vec::new(),
        Vec::new(),
        Vec::new(),
        Vec::new(),
        Vec::new(),
    );
    let mut seen = HashSet::new();
    let mut continuation = String::new();

    let mut push = |item: Value| {
        let kind = s(&item, "kind");
        let id = Some(s(&item, "videoId"))
            .filter(|v| !v.is_empty())
            .unwrap_or_else(|| s(&item, "browseId"));
        if !seen.insert(format!("{kind}:{id}")) {
            return;
        }
        all.push(item.clone());
        match kind {
            "song" | "episode" => songs.push(item),
            "video" => videos.push(item),
            "album" => albums.push(item),
            "artist" => artists.push(item),
            "playlist" | "podcast" => playlists.push(item),
            _ => {}
        }
    };

    for card in collect(data, "musicCardShelfRenderer") {
        let maybe_top = top_card(card);
        if top.is_null()
            && let Some(ref t) = maybe_top
        {
            top = t.clone();
        }
        for mut item in items(arr(Some(card), "contents"), 120, true) {
            if let Some(ref t) = maybe_top
                && s(t, "kind") == "artist"
                && !s(&item, "videoId").is_empty()
                && arr(Some(&item), "artists").is_empty()
            {
                item["artists"] = json!([{ "name": s(t, "title"), "id": s(t, "browseId") }]);
            }
            push(item);
        }
    }

    for shelf in collect(data, "musicShelfRenderer") {
        for item in items(arr(Some(shelf), "contents"), 120, !has_filter) {
            push(item);
        }
        if continuation.is_empty() {
            continuation = continuation_of(shelf);
        }
    }
    if continuation.is_empty() {
        continuation = continuation_of(data);
    }

    json!({
        "top": top,
        "songs": songs,
        "videos": videos,
        "albums": albums,
        "artists": artists,
        "playlists": playlists,
        "all": all,
        "continuation": continuation,
    })
}

pub fn parse_suggestions(data: &Value) -> Vec<String> {
    let mut out = Vec::new();
    let mut seen = HashSet::new();
    for item in collect(data, "searchSuggestionRenderer") {
        let mut q = text(item.get("suggestion"));
        if q.is_empty() {
            q = dig(item, &["navigationEndpoint", "searchEndpoint", "query"])
                .and_then(Value::as_str)
                .unwrap_or("")
                .to_string();
        }
        if !q.is_empty() && seen.insert(q.clone()) {
            out.push(q);
        }
    }
    out
}

fn more_endpoint(obj: &Value) -> Value {
    let be = dig(
        obj,
        &[
            "moreContentButton",
            "buttonRenderer",
            "navigationEndpoint",
            "browseEndpoint",
        ],
    )
    .or_else(|| dig(obj, &["bottomEndpoint", "browseEndpoint"]))
    .or_else(|| {
        dig(
            obj,
            &[
                "header",
                "musicCarouselShelfBasicHeaderRenderer",
                "moreContentButton",
                "buttonRenderer",
                "navigationEndpoint",
                "browseEndpoint",
            ],
        )
    });
    be.map(|b| s(b, "browseId"))
        .filter(|bid| !bid.is_empty())
        .map_or(
            Value::Null,
            |bid| json!({ "browseId": bid, "params": be.map_or("", |b| s(b, "params")) }),
        )
}

pub fn sections(data: &Value, thumb_px: u32) -> Vec<Value> {
    let list = first(data, "sectionListRenderer")
        .or_else(|| dig(data, &["continuationContents", "sectionListContinuation"]));
    let mut out = Vec::new();
    for c in arr(list, "contents") {
        let (title, raw, more) = if let Some(sh) = c.get("musicCarouselShelfRenderer") {
            (
                text(dig(
                    sh,
                    &["header", "musicCarouselShelfBasicHeaderRenderer", "title"],
                )),
                arr(Some(sh), "contents"),
                more_endpoint(sh),
            )
        } else if let Some(sh) = c.get("musicShelfRenderer") {
            (
                text(sh.get("title")),
                arr(Some(sh), "contents"),
                more_endpoint(sh),
            )
        } else if let Some(g) = c.get("gridRenderer") {
            (
                text(dig(g, &["header", "gridHeaderRenderer", "title"])),
                arr(Some(g), "items"),
                Value::Null,
            )
        } else {
            continue;
        };
        let rows = items(raw, thumb_px, false);
        if !rows.is_empty() {
            out.push(json!({ "title": title, "items": rows, "more": more }));
        }
    }
    out
}

fn responsive_header(data: &Value) -> Option<&Value> {
    first(data, "musicResponsiveHeaderRenderer")
        .or_else(|| {
            first(data, "musicEditablePlaylistDetailHeaderRenderer")
                .and_then(|e| dig(e, &["header", "musicResponsiveHeaderRenderer"]))
        })
        .or_else(|| first(data, "musicDetailHeaderRenderer"))
}

pub fn parse_album(data: &Value) -> Value {
    let h = responsive_header(data);
    let strap = runs(h.and_then(|v| v.get("straplineTextOne")));
    let mut artists = linked(strap, "artist");
    if artists.is_empty() && !strap.is_empty() {
        artists.push(json!({ "name": text(h.and_then(|v| v.get("straplineTextOne"))), "id": "" }));
    }
    let play = first_playlist_play(h.and_then(|v| v.get("buttons")));
    let thumb = best_thumb(thumbs_of(h.and_then(|v| v.get("thumbnail"))), 544);
    let shelf =
        first(data, "musicShelfRenderer").or_else(|| first(data, "musicPlaylistShelfRenderer"));
    let mut tracks = items(arr(shelf, "contents"), 120, false);
    let mut playlist_id = play
        .map(|p| s(p, "playlistId"))
        .filter(|pl| !is_radio_id(pl))
        .unwrap_or("")
        .to_string();
    let title = text(h.and_then(|v| v.get("title")));

    for t in &mut tracks {
        if arr(Some(t), "artists").is_empty() {
            t["artists"] = Value::Array(artists.clone());
        }
        if s(t, "thumb").is_empty() {
            t["thumb"] = Value::String(sized_image(&thumb, 120));
        }
        if t.get("album").is_none_or(Value::is_null) {
            t["album"] = json!({ "name": title, "id": "" });
        }
        if playlist_id.is_empty() {
            let pl = s(t, "playlistId");
            if !pl.is_empty() && !is_radio_id(pl) {
                playlist_id = pl.to_string();
            }
        }
    }
    if playlist_id.is_empty() {
        playlist_id = play.map_or("", |p| s(p, "playlistId")).to_string();
    }

    json!({
        "kind": "album",
        "title": title,
        "subtitle": join_segments(runs(h.and_then(|v| v.get("subtitle")))),
        "artists": artists,
        "thumb": thumb,
        "playlistId": playlist_id,
        "tracks": tracks,
    })
}

fn non_radio(cand: Option<&str>) -> Option<&str> {
    cand.filter(|p| !p.is_empty() && !is_radio_id(p))
}

pub fn parse_playlist(data: &Value, browse_id: &str) -> Value {
    let h = responsive_header(data);
    let shelf =
        first(data, "musicPlaylistShelfRenderer").or_else(|| first(data, "musicShelfRenderer"));
    let raw = if shelf.is_some() {
        arr(shelf, "contents")
    } else {
        first(data, "continuationItems")
            .or_else(|| {
                dig(
                    data,
                    &[
                        "continuationContents",
                        "musicPlaylistShelfContinuation",
                        "contents",
                    ],
                )
            })
            .and_then(Value::as_array)
            .map_or(&[][..], Vec::as_slice)
    };
    let mut tracks = items(raw, 120, false);
    let play = first_playlist_play(h.and_then(|v| v.get("buttons")));
    let radio = find_radio_ref(h.and_then(|v| v.get("buttons")));

    let playlist_id = non_radio(play.map(|p| s(p, "playlistId")))
        .or_else(|| non_radio(shelf.map(|sh| s(sh, "playlistId"))))
        .or_else(|| {
            tracks
                .iter()
                .find_map(|t| non_radio(Some(s(t, "playlistId"))))
        })
        .or_else(|| browse_id.strip_prefix("VL"))
        .or_else(|| play.map(|p| s(p, "playlistId")).filter(|p| !p.is_empty()))
        .unwrap_or("")
        .to_string();

    if !playlist_id.is_empty() && !is_radio_id(&playlist_id) {
        for t in &mut tracks {
            let cur = s(t, "playlistId");
            if cur.is_empty() || is_radio_id(cur) {
                t["playlistId"] = Value::String(playlist_id.clone());
            }
        }
    }

    let mut author = text(h.and_then(|v| v.get("straplineTextOne")));
    if author.is_empty() {
        author = h
            .and_then(|v| dig(v, &["facepile", "avatarStackViewModel", "text", "content"]))
            .and_then(Value::as_str)
            .unwrap_or("")
            .to_string();
    }

    json!({
        "kind": "playlist",
        "title": text(h.and_then(|v| v.get("title"))),
        "subtitle": join_segments(runs(h.and_then(|v| v.get("secondSubtitle").or_else(|| v.get("subtitle"))))),
        "author": author,
        "thumb": best_thumb(thumbs_of(h.and_then(|v| v.get("thumbnail"))), 544),
        "playlistId": playlist_id,
        "radio": radio,
        "tracks": tracks,
        "continuation": continuation_of(shelf.unwrap_or(data)),
    })
}

pub fn parse_artist(data: &Value) -> Value {
    let h = first(data, "musicImmersiveHeaderRenderer")
        .or_else(|| first(data, "musicVisualHeaderRenderer"))
        .or_else(|| responsive_header(data));

    let btn_ep = |btn: &str, key: &str| {
        h.and_then(|v| dig(v, &[btn, "buttonRenderer", "navigationEndpoint", key]))
    };
    let shuffle = btn_ep("playButton", "watchEndpoint")
        .and_then(endpoint_ref)
        .unwrap_or(Value::Null);
    let radio = btn_ep("startRadioButton", "watchEndpoint")
        .or_else(|| btn_ep("startRadioButton", "watchPlaylistEndpoint"))
        .and_then(endpoint_ref)
        .unwrap_or(Value::Null);

    let mut subtitle = text(h.and_then(|v| v.get("monthlyListenerCount")));
    if subtitle.is_empty() {
        subtitle = text(h.and_then(|v| {
            dig(
                v,
                &[
                    "subscriptionButton",
                    "subscribeButtonRenderer",
                    "subscriberCountText",
                ],
            )
        }));
    }

    json!({
        "kind": "artist",
        "title": text(h.and_then(|v| v.get("title"))),
        "subtitle": subtitle,
        "thumb": best_thumb(thumbs_of(h.and_then(|v| v.get("thumbnail"))), 544),
        "shuffle": shuffle,
        "radio": radio,
        "sections": sections(data, 240),
    })
}

pub fn parse_browse(id: &str, data: &Value) -> Value {
    if id.starts_with("MPRE") {
        return parse_album(data);
    }
    if id.starts_with("UC") || id.starts_with("MPLA") {
        return parse_artist(data);
    }
    if id.starts_with("VL") {
        return parse_playlist(data, id);
    }
    let title = responsive_header(data).map_or_default(|h| text(h.get("title")));
    json!({ "kind": "page", "title": title, "sections": sections(data, 240) })
}

#[derive(Debug, Clone, Default)]
pub struct WatchInfo {
    pub lyrics_id: String,
    pub like_status: String,
    pub queue: Vec<Track>,
    pub continuation: String,
}

fn parse_tracks(raw_list: &[Value], thumb_px: u32) -> Vec<Track> {
    items(raw_list, thumb_px, false)
        .into_iter()
        .filter_map(Track::from_value)
        .collect()
}

pub fn parse_watch_info(data: &Value) -> WatchInfo {
    let lyrics_id = collect(data, "tabRenderer")
        .into_iter()
        .filter(|tab| tab.get("unselectable").and_then(Value::as_bool) != Some(true))
        .filter_map(|tab| {
            dig(tab, &["endpoint", "browseEndpoint", "browseId"]).and_then(Value::as_str)
        })
        .find(|bid| bid.starts_with("MPLYt"))
        .unwrap_or("")
        .to_string();
    let like_status = extract_like_status(data).unwrap_or_default();
    let panel = first(data, "playlistPanelRenderer");
    WatchInfo {
        lyrics_id,
        like_status,
        queue: parse_tracks(arr(panel, "contents"), 120),
        continuation: panel.map_or_default(continuation_of),
    }
}

pub fn parse_queue_page(data: &Value) -> (Vec<Track>, String) {
    let c = dig(data, &["continuationContents", "playlistPanelContinuation"]);
    (
        parse_tracks(arr(c, "contents"), 120),
        c.map_or_default(continuation_of),
    )
}

pub fn parse_queue_entries(data: &Value) -> Vec<Track> {
    let raw: Vec<Value> = arr(Some(data), "queueDatas")
        .iter()
        .filter_map(|qd| qd.get("content").cloned())
        .collect();
    parse_tracks(&raw, 120)
}

pub fn parse_lyrics(timed_data: Option<&Value>, plain_data: Option<&Value>) -> Value {
    if let Some(timed) = timed_data.and_then(|td| first(td, "timedLyricsData")) {
        let rows = arr(Some(timed), "timedLyricsData");
        if !rows.is_empty() {
            let ms = |row: &Value, key: &str| {
                dig(row, &["cueRange", key])
                    .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                    .unwrap_or(0)
            };
            let mut lines: Vec<(u64, u64, &str)> = rows
                .iter()
                .map(|row| {
                    (
                        ms(row, "startTimeMilliseconds"),
                        ms(row, "endTimeMilliseconds"),
                        s(row, "lyricLine"),
                    )
                })
                .collect();
            lines.sort_by_key(|(t, _, _)| *t);
            let json_lines: Vec<Value> = lines
                .into_iter()
                .map(|(t, end, line)| json!({ "t": t, "end": end, "text": line }))
                .collect();
            return json!({
                "kind": "timed",
                "lines": json_lines,
                "text": "",
                "source": s(timed, "sourceMessage"),
            });
        }
    }
    if let Some(plain) = plain_data.and_then(|pd| first(pd, "musicDescriptionShelfRenderer")) {
        let body = text(plain.get("description"));
        if !body.is_empty() {
            return json!({
                "kind": "plain",
                "lines": [],
                "text": body,
                "source": text(plain.get("footer")),
            });
        }
    }
    json!({ "kind": "none", "lines": [], "text": "", "source": "" })
}

pub fn parse_account_info(data: &Value) -> Value {
    let header = first(data, "activeAccountHeaderRenderer");
    let mut email = text(header.and_then(|h| h.get("email")));
    if email.is_empty() {
        email = text(header.and_then(|h| h.get("channelHandle")));
    }
    json!({
        "name": text(header.and_then(|h| h.get("accountName"))),
        "email": email,
        "avatar": best_thumb(thumbs_of(header.and_then(|h| h.get("accountPhoto"))), 64),
    })
}

/// Extract all selectable channels / Brand Accounts from `account/account_menu` (or `getAccountSwitcherEndpoint`).
pub fn parse_account_channels(data: &Value) -> Vec<AccountChannel> {
    let mut out = Vec::new();
    let mut seen = HashSet::new();
    for item in collect(data, "accountItem") {
        let name = text(item.get("accountName"));
        if name.is_empty() {
            continue;
        }
        let page_id = dig(
            item,
            &[
                "serviceEndpoint",
                "selectActiveIdentityEndpoint",
                "supportedTokens",
            ],
        )
        .and_then(Value::as_array)
        .and_then(|tokens| {
            tokens
                .iter()
                .find_map(|tok| dig(tok, &["pageIdToken", "pageId"]).and_then(Value::as_str))
        })
        .unwrap_or("")
        .to_string();
        if seen.insert(format!("{name}:{page_id}")) {
            out.push(AccountChannel {
                name,
                handle: text(item.get("channelHandle")),
                avatar: best_thumb(thumbs_of(item.get("accountPhoto")), 64),
                page_id,
                selected: item
                    .get("isSelected")
                    .and_then(Value::as_bool)
                    .unwrap_or(false),
            });
        }
    }
    out
}

pub fn parse_add_to_playlist(data: &Value) -> Value {
    let mut playlists = Vec::new();
    let mut seen = HashSet::new();
    for opt in collect(data, "playlistAddToOptionRenderer") {
        let id = s(opt, "playlistId");
        if id.is_empty() || !seen.insert(id.to_string()) {
            continue;
        }
        let mut entry = json!({
            "playlistId": id,
            "title": text(opt.get("title")),
            "count": text(opt.get("shortBylineText")),
        });
        if s(opt, "containsSelectedVideos") == "ALL" {
            entry["hasTrack"] = Value::Bool(true);
        }
        playlists.push(entry);
    }
    json!({ "playlists": playlists })
}

pub fn parse_playlist_edit_result(res: &Value) -> &'static str {
    let status = s(res, "status");
    if status == "STATUS_SUCCEEDED" {
        return "added";
    }
    if first(res, "notificationActionRenderer").is_some() || status == "STATUS_FAILED" {
        return "duplicate";
    }
    "failed"
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn resizes_google_images() {
        let u = "https://lh3.googleusercontent.com/abc=w60-h60-l90-rj";
        assert_eq!(
            sized_image(u, 544),
            "https://lh3.googleusercontent.com/abc=w544-h544-l90-rj"
        );
    }

    #[test]
    fn parses_durations() {
        assert_eq!(parse_seconds("3:45"), 225);
        assert_eq!(parse_seconds("1:02:03"), 3723);
        assert_eq!(parse_seconds("bad"), 0);
    }

    #[test]
    fn prefers_real_playlist_over_radio() {
        assert_eq!(
            resolve_playlist_id("playlist", "VLLM", Some(&json!({"playlistId": "RDAMPLLM"}))),
            "LM"
        );
        assert_eq!(
            resolve_playlist_id("playlist", "VLPL123", Some(&json!({"playlistId": "PL123"}))),
            "PL123"
        );
    }
}
