use std::collections::HashSet;

use serde_json::{Value, json};
use swampbox_core::model::{AccountChannel, LibrarySection, SearchFilter};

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
        LibrarySection::Songs => "FEmusic_liked_videos",
        LibrarySection::Albums => "FEmusic_liked_albums",
        LibrarySection::Artists => "FEmusic_library_corpus_track_artists",
        LibrarySection::History => "FEmusic_history",
    }
}

pub fn is_radio_id(id: &str) -> bool {
    id.starts_with("RD")
}

pub fn text(node: Option<&Value>) -> String {
    let Some(node) = node else {
        return String::new();
    };
    if let Some(s) = node.as_str() {
        return s.to_string();
    }
    if let Some(s) = node.get("simpleText").and_then(Value::as_str) {
        return s.to_string();
    }
    if let Some(s) = node.get("content").and_then(Value::as_str) {
        return s.to_string();
    }
    if let Some(runs) = node.get("runs").and_then(Value::as_array) {
        return runs
            .iter()
            .filter_map(|r| r.get("text").and_then(Value::as_str))
            .collect::<String>();
    }
    String::new()
}

fn runs(node: Option<&Value>) -> &[Value] {
    node.and_then(|n| n.get("runs"))
        .and_then(Value::as_array)
        .map_or(&[], Vec::as_slice)
}

fn dig<'a>(mut cur: &'a Value, path: &[&str]) -> Option<&'a Value> {
    for key in path {
        cur = cur.get(*key)?;
    }
    Some(cur)
}

pub fn collect<'a>(obj: &'a Value, key: &str) -> Vec<&'a Value> {
    let mut out = Vec::new();
    collect_rec(obj, key, &mut out, 0);
    out
}

fn collect_rec<'a>(obj: &'a Value, key: &str, out: &mut Vec<&'a Value>, depth: usize) {
    if depth > 18 {
        return;
    }
    match obj {
        Value::Array(arr) => {
            for item in arr {
                collect_rec(item, key, out, depth + 1);
            }
        }
        Value::Object(map) => {
            if let Some(v) = map.get(key)
                && !v.is_null()
            {
                out.push(v);
            }
            for val in map.values() {
                if val.is_object() || val.is_array() {
                    collect_rec(val, key, out, depth + 1);
                }
            }
        }
        _ => {}
    }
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
    if raw_url.is_empty() {
        return String::new();
    }
    if !(raw_url.contains("googleusercontent.com") || raw_url.contains("ggpht.com")) {
        return raw_url.to_string();
    }
    if let Some(pos) = raw_url.find("=w") {
        let rest = &raw_url[pos + 2..];
        let digits_w: usize = rest.bytes().take_while(u8::is_ascii_digit).count();
        if digits_w > 0 && rest[digits_w..].starts_with("-h") {
            let after_h = &rest[digits_w + 2..];
            let digits_h: usize = after_h.bytes().take_while(u8::is_ascii_digit).count();
            if digits_h > 0 {
                let tail_start = pos + 2 + digits_w + 2 + digits_h;
                let end = raw_url[tail_start..]
                    .find('&')
                    .map_or(raw_url.len(), |i| tail_start + i);
                return format!("{}=w{px}-h{px}-l90-rj{}", &raw_url[..pos], &raw_url[end..]);
            }
        }
    }
    if let Some(pos) = raw_url.find("=s") {
        let rest = &raw_url[pos + 2..];
        let digits: usize = rest.bytes().take_while(u8::is_ascii_digit).count();
        if digits > 0 {
            let tail_start = pos + 2 + digits;
            let end = raw_url[tail_start..]
                .find('&')
                .map_or(raw_url.len(), |i| tail_start + i);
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
    let mut list: Vec<(&str, u32)> = thumbs
        .iter()
        .filter_map(|t| {
            let url = t.get("url").and_then(Value::as_str)?;
            if url.is_empty() {
                return None;
            }
            let w = t.get("width").and_then(Value::as_u64).unwrap_or(0) as u32;
            Some((url, w))
        })
        .collect();
    if list.is_empty() {
        return String::new();
    }
    list.sort_by_key(|(_, w)| *w);
    let chosen = list
        .iter()
        .find(|(_, w)| *w >= px)
        .or_else(|| list.last())
        .map_or("", |(u, _)| *u);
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
    let s = raw.trim();
    let parts: Vec<&str> = s.split(':').collect();
    if !(2..=3).contains(&parts.len()) {
        return 0;
    }
    let mut acc = 0u64;
    for (idx, p) in parts.iter().enumerate() {
        if p.is_empty() || (idx > 0 && p.len() != 2) || !p.bytes().all(|b| b.is_ascii_digit()) {
            return 0;
        }
        let Ok(v) = p.parse::<u64>() else {
            return 0;
        };
        acc = acc * 60 + v;
    }
    acc
}

fn is_bullet_separator(s: &str) -> bool {
    let t = s.trim();
    t == "•" || t == "·"
}

fn segments(run_list: &[Value]) -> Vec<Vec<&Value>> {
    let mut out = Vec::new();
    let mut cur = Vec::new();
    for r in run_list {
        let t = r.get("text").and_then(Value::as_str).unwrap_or("");
        if is_bullet_separator(t) {
            if !cur.is_empty() {
                out.push(cur);
                cur = Vec::new();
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

fn linked(run_list: &[Value], want_kind: &str) -> Vec<Value> {
    let mut out = Vec::new();
    let mut seen = HashSet::new();
    for r in run_list {
        let Some(be) = dig(r, &["navigationEndpoint", "browseEndpoint"]) else {
            continue;
        };
        let Some(id) = be.get("browseId").and_then(Value::as_str) else {
            continue;
        };
        if kind_of_page(page_type(be)) != want_kind {
            continue;
        }
        let name = r.get("text").and_then(Value::as_str).unwrap_or("").trim();
        if name.is_empty() || !seen.insert(id.to_string()) {
            continue;
        }
        out.push(json!({ "name": name, "id": id }));
    }
    out
}

fn first_watch_endpoint(obj: Option<&Value>) -> Option<&Value> {
    let obj = obj?;
    collect(obj, "watchEndpoint").into_iter().find(|ep| {
        ep.get("videoId")
            .and_then(Value::as_str)
            .is_some_and(|s| !s.is_empty())
    })
}

fn first_playlist_play(obj: Option<&Value>) -> Option<&Value> {
    let obj = obj?;
    let mut eps = collect(obj, "watchPlaylistEndpoint");
    eps.extend(collect(obj, "watchEndpoint"));
    let mut radio_fallback = None;
    for ep in eps {
        let Some(pl) = ep.get("playlistId").and_then(Value::as_str) else {
            continue;
        };
        if pl.is_empty() {
            continue;
        }
        if !is_radio_id(pl) {
            return Some(ep);
        }
        if radio_fallback.is_none() {
            radio_fallback = Some(ep);
        }
    }
    radio_fallback
}

pub fn resolve_playlist_id(kind: &str, browse_id: &str, play_ep: Option<&Value>) -> String {
    if let Some(pl) = play_ep
        .and_then(|e| e.get("playlistId"))
        .and_then(Value::as_str)
        && !pl.is_empty()
        && !is_radio_id(pl)
    {
        return pl.to_string();
    }
    if kind == "playlist"
        && let Some(stripped) = browse_id.strip_prefix("VL")
    {
        return stripped.to_string();
    }
    play_ep
        .and_then(|e| e.get("playlistId"))
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_string()
}

fn menu_radio(obj: &Value) -> Value {
    let Some(menu) = obj.get("menu") else {
        return Value::Null;
    };
    for ep in collect(menu, "watchEndpoint") {
        if let Some(pl) = ep.get("playlistId").and_then(Value::as_str)
            && is_radio_id(pl)
        {
            return json!({
                "videoId": ep.get("videoId").and_then(Value::as_str).unwrap_or(""),
                "playlistId": pl,
                "params": ep.get("params").and_then(Value::as_str).unwrap_or(""),
            });
        }
    }
    for ep in collect(menu, "watchPlaylistEndpoint") {
        if let Some(pl) = ep.get("playlistId").and_then(Value::as_str)
            && is_radio_id(pl)
        {
            return json!({
                "playlistId": pl,
                "params": ep.get("params").and_then(Value::as_str).unwrap_or(""),
            });
        }
    }
    Value::Null
}

#[allow(clippy::too_many_arguments, clippy::needless_pass_by_value)]
fn make_track(
    kind: &str,
    video_id: &str,
    title: String,
    artists: Vec<Value>,
    album: Value,
    duration: u64,
    thumb: String,
    playlist_id: &str,
    params: &str,
    radio: Value,
) -> Value {
    json!({
        "kind": kind,
        "videoId": video_id,
        "title": title,
        "artists": artists,
        "album": album,
        "duration": duration,
        "thumb": thumb,
        "playlistId": playlist_id,
        "params": params,
        "radio": radio,
    })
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

    let mut rest: Vec<Value> = Vec::new();
    for col in cols.iter().skip(1) {
        let col_runs = runs(*col);
        if !rest.is_empty() && !col_runs.is_empty() {
            rest.push(json!({ "text": " • " }));
        }
        rest.extend(col_runs.iter().cloned());
    }

    let thumb = best_thumb(thumbs_of(r.get("thumbnail")), thumb_px);
    if let Some(be) = dig(r, &["navigationEndpoint", "browseEndpoint"])
        && let Some(bid) = be.get("browseId").and_then(Value::as_str)
        && !bid.is_empty()
    {
        let pt = kind_of_page(page_type(be));
        let kind = if pt.is_empty() { "playlist" } else { pt };
        let segs = segments(&rest);
        let play =
            first_playlist_play(r.get("overlay")).or_else(|| first_playlist_play(r.get("menu")));
        let subtitle = segs
            .iter()
            .map(|s| seg_text(s))
            .filter(|s| !s.is_empty())
            .collect::<Vec<_>>()
            .join(" · ");
        return Some(json!({
            "kind": kind,
            "browseId": bid,
            "title": title,
            "subtitle": subtitle,
            "artists": linked(&rest, "artist"),
            "thumb": thumb,
            "playlistId": resolve_playlist_id(kind, bid, play),
        }));
    }

    let we = first_watch_endpoint(cols.first().copied().flatten())
        .or_else(|| first_watch_endpoint(r.get("overlay")));
    let video_id = dig(r, &["playlistItemData", "videoId"])
        .and_then(Value::as_str)
        .filter(|s| !s.is_empty())
        .or_else(|| we.and_then(|w| w.get("videoId")).and_then(Value::as_str))?;
    if video_id.is_empty() {
        return None;
    }

    let mut artists = linked(&rest, "artist");
    let album = linked(&rest, "album")
        .into_iter()
        .next()
        .unwrap_or(Value::Null);
    let mut dur = 0u64;
    if let Some(fixed) = r.get("fixedColumns").and_then(Value::as_array) {
        for fc in fixed {
            let s = parse_seconds(&text(dig(
                fc,
                &["musicResponsiveListItemFixedColumnRenderer", "text"],
            )));
            if s > 0 {
                dur = s;
                break;
            }
        }
    }
    let segs2 = segments(&rest);
    if dur == 0 {
        for seg in &segs2 {
            let s = parse_seconds(&seg_text(seg));
            if s > 0 {
                dur = s;
                break;
            }
        }
    }

    if artists.is_empty() {
        let col1_runs = runs(cols.get(1).copied().flatten());
        let line = segments(col1_runs);
        let start = usize::from(flat && line.len() > 1);
        for seg in line.iter().skip(start) {
            let s = seg_text(seg);
            if s.is_empty()
                || parse_seconds(&s) > 0
                || (s.len() == 4 && s.bytes().all(|b| b.is_ascii_digit()))
                || s.bytes().any(|b| b.is_ascii_digit())
            {
                continue;
            }
            artists.push(json!({ "name": s, "id": "" }));
            break;
        }
    }

    let raw_pl = we
        .and_then(|w| w.get("playlistId"))
        .and_then(Value::as_str)
        .unwrap_or("");
    let raw_params = we
        .and_then(|w| w.get("params"))
        .and_then(Value::as_str)
        .unwrap_or("");

    Some(make_track(
        kind_of_video(video_type(we)),
        video_id,
        title,
        artists,
        album,
        dur,
        thumb,
        raw_pl,
        raw_params,
        menu_radio(r),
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
        && let Some(bid) = be.get("browseId").and_then(Value::as_str)
        && !bid.is_empty()
    {
        let pt = kind_of_page(page_type(be));
        let kind = if pt.is_empty() { "playlist" } else { pt };
        let play = first_playlist_play(r.get("thumbnailOverlay"))
            .or_else(|| first_playlist_play(r.get("menu")));
        let subtitle = segments(sub_runs)
            .iter()
            .map(|s| seg_text(s))
            .filter(|s| !s.is_empty())
            .collect::<Vec<_>>()
            .join(" · ");
        return Some(json!({
            "kind": kind,
            "browseId": bid,
            "title": title,
            "subtitle": subtitle,
            "artists": linked(sub_runs, "artist"),
            "thumb": thumb,
            "playlistId": resolve_playlist_id(kind, bid, play),
        }));
    }

    let we = nav
        .and_then(|n| n.get("watchEndpoint"))
        .or_else(|| first_watch_endpoint(r.get("thumbnailOverlay")));
    if let Some(we) = we
        && let Some(vid) = we.get("videoId").and_then(Value::as_str)
        && !vid.is_empty()
    {
        let mut artists = linked(sub_runs, "artist");
        if artists.is_empty()
            && !sub_runs.is_empty()
            && let Some(first) = segments(sub_runs)
                .iter()
                .map(|s| seg_text(s))
                .find(|s| !s.is_empty())
        {
            artists.push(json!({ "name": first, "id": "" }));
        }
        return Some(make_track(
            kind_of_video(video_type(Some(we))),
            vid,
            title,
            artists,
            linked(sub_runs, "album")
                .into_iter()
                .next()
                .unwrap_or(Value::Null),
            0,
            thumb,
            we.get("playlistId").and_then(Value::as_str).unwrap_or(""),
            we.get("params").and_then(Value::as_str).unwrap_or(""),
            Value::Null,
        ));
    }

    if let Some(wpe) = nav.and_then(|n| n.get("watchPlaylistEndpoint"))
        && let Some(pl) = wpe.get("playlistId").and_then(Value::as_str)
        && !pl.is_empty()
    {
        let subtitle = segments(sub_runs)
            .iter()
            .map(|s| seg_text(s))
            .filter(|s| !s.is_empty())
            .collect::<Vec<_>>()
            .join(" · ");
        return Some(json!({
            "kind": "playlist",
            "browseId": format!("VL{pl}"),
            "title": title,
            "subtitle": subtitle,
            "artists": [],
            "thumb": thumb,
            "playlistId": pl,
        }));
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
    let vid = r.get("videoId").and_then(Value::as_str)?;
    if vid.is_empty() {
        return None;
    }

    let long_by = runs(r.get("longBylineText"));
    let by = if long_by.is_empty() {
        runs(r.get("shortBylineText"))
    } else {
        long_by
    };
    let mut artists = linked(by, "artist");
    if artists.is_empty()
        && let Some(first) = segments(by)
            .iter()
            .map(|s| seg_text(s))
            .find(|s| !s.is_empty())
    {
        artists.push(json!({ "name": first, "id": "" }));
    }
    let we = dig(r, &["navigationEndpoint", "watchEndpoint"]);
    Some(make_track(
        kind_of_video(video_type(we)),
        vid,
        text(r.get("title")),
        artists,
        linked(by, "album")
            .into_iter()
            .next()
            .unwrap_or(Value::Null),
        parse_seconds(&text(r.get("lengthText"))),
        best_thumb(thumbs_of(r.get("thumbnail")), thumb_px),
        we.and_then(|w| w.get("playlistId"))
            .and_then(Value::as_str)
            .unwrap_or(""),
        we.and_then(|w| w.get("params"))
            .and_then(Value::as_str)
            .unwrap_or(""),
        Value::Null,
    ))
}

pub fn items(raw_list: &[Value], thumb_px: u32, flat: bool) -> Vec<Value> {
    let mut out = Vec::new();
    for row in raw_list {
        let parsed = if let Some(r) = row.get("musicResponsiveListItemRenderer") {
            list_item(r, thumb_px, flat)
        } else if let Some(r) = row.get("musicTwoRowItemRenderer") {
            two_row(r, thumb_px)
        } else if row.get("playlistPanelVideoRenderer").is_some()
            || row.get("playlistPanelVideoWrapperRenderer").is_some()
        {
            panel_video(row, thumb_px)
        } else {
            None
        };
        if let Some(p) = parsed {
            out.push(p);
        }
    }
    out
}

pub fn continuation_of(obj: &Value) -> String {
    if let Some(c) = collect(obj, "nextContinuationData")
        .first()
        .and_then(|v| v.get("continuation"))
        .and_then(Value::as_str)
        && !c.is_empty()
    {
        return c.to_string();
    }
    if let Some(t) = collect(obj, "continuationCommand")
        .first()
        .and_then(|v| v.get("token"))
        .and_then(Value::as_str)
        && !t.is_empty()
    {
        return t.to_string();
    }
    String::new()
}

pub fn grid_token(data: &Value) -> String {
    for grid in collect(data, "gridRenderer") {
        let tok = continuation_of(grid);
        if !tok.is_empty() {
            return tok;
        }
    }
    continuation_of(data)
}

pub fn grid_page(data: &Value, thumb_px: u32) -> (Vec<Value>, String) {
    let g = dig(data, &["continuationContents", "gridContinuation"])
        .or_else(|| dig(data, &["continuationContents", "sectionListContinuation"]));
    let raw = g
        .and_then(|v| v.get("contents").or_else(|| v.get("items")))
        .and_then(Value::as_array)
        .map_or(&[][..], Vec::as_slice);
    let parsed = items(raw, thumb_px, false);
    let cont = g
        .map(continuation_of)
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| continuation_of(data));
    (parsed, cont)
}

fn top_card(card: &Value) -> Option<Value> {
    let sub = runs(card.get("subtitle"));
    let thumb = best_thumb(thumbs_of(card.get("thumbnail")), 240);
    let nav = card
        .get("onTap")
        .or_else(|| card.pointer("/title/runs/0/navigationEndpoint"));

    if let Some(be) = nav.and_then(|n| n.get("browseEndpoint"))
        && let Some(bid) = be.get("browseId").and_then(Value::as_str)
        && !bid.is_empty()
    {
        let pt = kind_of_page(page_type(be));
        let kind = if pt.is_empty() { "playlist" } else { pt };
        let play = first_playlist_play(card.get("buttons"));
        let subtitle = segments(sub)
            .iter()
            .map(|s| seg_text(s))
            .filter(|s| !s.is_empty())
            .collect::<Vec<_>>()
            .join(" · ");
        return Some(json!({
            "kind": kind,
            "browseId": bid,
            "title": text(card.get("title")),
            "subtitle": subtitle,
            "artists": linked(sub, "artist"),
            "thumb": thumb,
            "playlistId": resolve_playlist_id(kind, bid, play),
        }));
    }
    let we = nav
        .and_then(|n| n.get("watchEndpoint"))
        .or_else(|| first_watch_endpoint(card.get("buttons")));
    if let Some(we) = we
        && let Some(vid) = we.get("videoId").and_then(Value::as_str)
        && !vid.is_empty()
    {
        return Some(make_track(
            kind_of_video(video_type(Some(we))),
            vid,
            text(card.get("title")),
            linked(sub, "artist"),
            linked(sub, "album")
                .into_iter()
                .next()
                .unwrap_or(Value::Null),
            0,
            thumb,
            we.get("playlistId").and_then(Value::as_str).unwrap_or(""),
            "",
            Value::Null,
        ));
    }
    None
}

pub fn parse_search(data: &Value, has_filter: bool) -> Value {
    let mut top = Value::Null;
    let mut songs = Vec::new();
    let mut videos = Vec::new();
    let mut albums = Vec::new();
    let mut artists = Vec::new();
    let mut playlists = Vec::new();
    let mut all = Vec::new();
    let mut seen = HashSet::new();
    let mut continuation = String::new();

    let mut push = |item: Value| {
        let kind = item.get("kind").and_then(Value::as_str).unwrap_or("");
        let id = item
            .get("videoId")
            .and_then(Value::as_str)
            .filter(|s| !s.is_empty())
            .or_else(|| item.get("browseId").and_then(Value::as_str))
            .unwrap_or("");
        let key = format!("{kind}:{id}");
        if !seen.insert(key) {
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
        let raw = card
            .get("contents")
            .and_then(Value::as_array)
            .map_or(&[][..], Vec::as_slice);
        for mut item in items(raw, 120, true) {
            if let Some(ref t) = maybe_top
                && t.get("kind").and_then(Value::as_str) == Some("artist")
                && item
                    .get("videoId")
                    .and_then(Value::as_str)
                    .is_some_and(|s| !s.is_empty())
                && item
                    .get("artists")
                    .and_then(Value::as_array)
                    .is_some_and(Vec::is_empty)
            {
                item["artists"] = json!([{
                    "name": t.get("title").and_then(Value::as_str).unwrap_or(""),
                    "id": t.get("browseId").and_then(Value::as_str).unwrap_or(""),
                }]);
            }
            push(item);
        }
    }

    for shelf in collect(data, "musicShelfRenderer") {
        let raw = shelf
            .get("contents")
            .and_then(Value::as_array)
            .map_or(&[][..], Vec::as_slice);
        for item in items(raw, 120, !has_filter) {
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
    for s in collect(data, "searchSuggestionRenderer") {
        let mut q = text(s.get("suggestion"));
        if q.is_empty() {
            q = dig(s, &["navigationEndpoint", "searchEndpoint", "query"])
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
    match be.and_then(|b| b.get("browseId")).and_then(Value::as_str) {
        Some(bid) if !bid.is_empty() => json!({
            "browseId": bid,
            "params": be.and_then(|b| b.get("params")).and_then(Value::as_str).unwrap_or(""),
        }),
        _ => Value::Null,
    }
}

pub fn sections(data: &Value, thumb_px: u32) -> Vec<Value> {
    let mut out = Vec::new();
    let list = collect(data, "sectionListRenderer")
        .into_iter()
        .next()
        .or_else(|| dig(data, &["continuationContents", "sectionListContinuation"]));
    let contents = list
        .and_then(|l| l.get("contents"))
        .and_then(Value::as_array)
        .map_or(&[][..], Vec::as_slice);

    for c in contents {
        if let Some(sh) = c.get("musicCarouselShelfRenderer") {
            let title = text(dig(
                sh,
                &["header", "musicCarouselShelfBasicHeaderRenderer", "title"],
            ));
            let raw = sh
                .get("contents")
                .and_then(Value::as_array)
                .map_or(&[][..], Vec::as_slice);
            let rows = items(raw, thumb_px, false);
            if !rows.is_empty() {
                out.push(json!({ "title": title, "items": rows, "more": more_endpoint(sh) }));
            }
        } else if let Some(sh) = c.get("musicShelfRenderer") {
            let title = text(sh.get("title"));
            let raw = sh
                .get("contents")
                .and_then(Value::as_array)
                .map_or(&[][..], Vec::as_slice);
            let rows = items(raw, thumb_px, false);
            if !rows.is_empty() {
                out.push(json!({ "title": title, "items": rows, "more": more_endpoint(sh) }));
            }
        } else if let Some(g) = c.get("gridRenderer") {
            let title = text(dig(g, &["header", "gridHeaderRenderer", "title"]));
            let raw = g
                .get("items")
                .and_then(Value::as_array)
                .map_or(&[][..], Vec::as_slice);
            let rows = items(raw, thumb_px, false);
            if !rows.is_empty() {
                out.push(json!({ "title": title, "items": rows, "more": Value::Null }));
            }
        }
    }
    out
}

fn responsive_header(data: &Value) -> Option<&Value> {
    collect(data, "musicResponsiveHeaderRenderer")
        .into_iter()
        .next()
        .or_else(|| {
            collect(data, "musicEditablePlaylistDetailHeaderRenderer")
                .into_iter()
                .next()
                .and_then(|e| dig(e, &["header", "musicResponsiveHeaderRenderer"]))
        })
        .or_else(|| {
            collect(data, "musicDetailHeaderRenderer")
                .into_iter()
                .next()
        })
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
    let shelf = collect(data, "musicShelfRenderer")
        .into_iter()
        .next()
        .or_else(|| {
            collect(data, "musicPlaylistShelfRenderer")
                .into_iter()
                .next()
        });
    let raw = shelf
        .and_then(|s| s.get("contents"))
        .and_then(Value::as_array)
        .map_or(&[][..], Vec::as_slice);
    let mut tracks = items(raw, 120, false);
    let mut playlist_id = play
        .and_then(|p| p.get("playlistId"))
        .and_then(Value::as_str)
        .filter(|s| !is_radio_id(s))
        .unwrap_or("")
        .to_string();
    let title = text(h.and_then(|v| v.get("title")));
    for t in &mut tracks {
        if t.get("artists")
            .and_then(Value::as_array)
            .is_some_and(Vec::is_empty)
        {
            t["artists"] = Value::Array(artists.clone());
        }
        if t.get("thumb")
            .and_then(Value::as_str)
            .unwrap_or("")
            .is_empty()
        {
            t["thumb"] = Value::String(sized_image(&thumb, 120));
        }
        if t.get("album").is_none_or(Value::is_null) {
            t["album"] = json!({ "name": title, "id": "" });
        }
        if playlist_id.is_empty()
            && let Some(pl) = t.get("playlistId").and_then(Value::as_str)
            && !pl.is_empty()
            && !is_radio_id(pl)
        {
            playlist_id = pl.to_string();
        }
    }
    if playlist_id.is_empty()
        && let Some(pl) = play
            .and_then(|p| p.get("playlistId"))
            .and_then(Value::as_str)
    {
        playlist_id = pl.to_string();
    }
    let subtitle = segments(runs(h.and_then(|v| v.get("subtitle"))))
        .iter()
        .map(|s| seg_text(s))
        .filter(|s| !s.is_empty())
        .collect::<Vec<_>>()
        .join(" · ");
    json!({
        "kind": "album",
        "title": title,
        "subtitle": subtitle,
        "artists": artists,
        "thumb": thumb,
        "playlistId": playlist_id,
        "tracks": tracks,
    })
}

pub fn parse_playlist(data: &Value, browse_id: &str) -> Value {
    let h = responsive_header(data);
    let shelf = collect(data, "musicPlaylistShelfRenderer")
        .into_iter()
        .next()
        .or_else(|| collect(data, "musicShelfRenderer").into_iter().next());

    let raw = if let Some(s) = shelf {
        s.get("contents")
            .and_then(Value::as_array)
            .map_or(&[][..], Vec::as_slice)
    } else {
        collect(data, "continuationItems")
            .into_iter()
            .next()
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

    let mut radio = Value::Null;
    if let Some(btns) = h.and_then(|v| v.get("buttons")) {
        let mut eps = collect(btns, "watchPlaylistEndpoint");
        eps.extend(collect(btns, "watchEndpoint"));
        for ep in eps {
            if let Some(pl) = ep.get("playlistId").and_then(Value::as_str)
                && is_radio_id(pl)
            {
                radio = json!({
                    "videoId": ep.get("videoId").and_then(Value::as_str).unwrap_or(""),
                    "playlistId": pl,
                    "params": ep.get("params").and_then(Value::as_str).unwrap_or(""),
                });
                break;
            }
        }
    }

    let mut playlist_id = play
        .and_then(|p| p.get("playlistId"))
        .and_then(Value::as_str)
        .filter(|s| !is_radio_id(s))
        .unwrap_or("")
        .to_string();
    if playlist_id.is_empty()
        && let Some(pl) = shelf
            .and_then(|s| s.get("playlistId"))
            .and_then(Value::as_str)
        && !is_radio_id(pl)
    {
        playlist_id = pl.to_string();
    }
    if playlist_id.is_empty()
        && let Some(found) = tracks.iter().find_map(|t| {
            t.get("playlistId")
                .and_then(Value::as_str)
                .filter(|s| !s.is_empty() && !is_radio_id(s))
        })
    {
        playlist_id = found.to_string();
    }
    if playlist_id.is_empty()
        && let Some(stripped) = browse_id.strip_prefix("VL")
    {
        playlist_id = stripped.to_string();
    }
    if playlist_id.is_empty()
        && let Some(pl) = play
            .and_then(|p| p.get("playlistId"))
            .and_then(Value::as_str)
    {
        playlist_id = pl.to_string();
    }

    if !playlist_id.is_empty() && !is_radio_id(&playlist_id) {
        for t in &mut tracks {
            let cur = t.get("playlistId").and_then(Value::as_str).unwrap_or("");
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
    let subtitle =
        segments(runs(h.and_then(|v| {
            v.get("secondSubtitle").or_else(|| v.get("subtitle"))
        })))
        .iter()
        .map(|s| seg_text(s))
        .filter(|s| !s.is_empty())
        .collect::<Vec<_>>()
        .join(" · ");

    json!({
        "kind": "playlist",
        "title": text(h.and_then(|v| v.get("title"))),
        "subtitle": subtitle,
        "author": author,
        "thumb": best_thumb(thumbs_of(h.and_then(|v| v.get("thumbnail"))), 544),
        "playlistId": playlist_id,
        "radio": radio,
        "tracks": tracks,
        "continuation": continuation_of(shelf.unwrap_or(data)),
    })
}

pub fn parse_artist(data: &Value) -> Value {
    let h = collect(data, "musicImmersiveHeaderRenderer")
        .into_iter()
        .next()
        .or_else(|| {
            collect(data, "musicVisualHeaderRenderer")
                .into_iter()
                .next()
        })
        .or_else(|| responsive_header(data));

    let shuffle = h
        .and_then(|v| {
            dig(
                v,
                &[
                    "playButton",
                    "buttonRenderer",
                    "navigationEndpoint",
                    "watchEndpoint",
                ],
            )
        })
        .and_then(|ep| {
            let pl = ep.get("playlistId").and_then(Value::as_str)?;
            Some(json!({
                "videoId": ep.get("videoId").and_then(Value::as_str).unwrap_or(""),
                "playlistId": pl,
                "params": ep.get("params").and_then(Value::as_str).unwrap_or(""),
            }))
        })
        .unwrap_or(Value::Null);

    let radio = h
        .and_then(|v| {
            dig(
                v,
                &[
                    "startRadioButton",
                    "buttonRenderer",
                    "navigationEndpoint",
                    "watchEndpoint",
                ],
            )
            .or_else(|| {
                dig(
                    v,
                    &[
                        "startRadioButton",
                        "buttonRenderer",
                        "navigationEndpoint",
                        "watchPlaylistEndpoint",
                    ],
                )
            })
        })
        .and_then(|ep| {
            let pl = ep.get("playlistId").and_then(Value::as_str)?;
            Some(json!({
                "videoId": ep.get("videoId").and_then(Value::as_str).unwrap_or(""),
                "playlistId": pl,
                "params": ep.get("params").and_then(Value::as_str).unwrap_or(""),
            }))
        })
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
    json!({
        "kind": "page",
        "title": title,
        "sections": sections(data, 240),
    })
}

#[derive(Debug, Clone, Default)]
pub struct WatchInfo {
    pub lyrics_id: String,
    pub like_status: String,
    pub queue: Vec<Value>,
    pub continuation: String,
}

pub fn parse_watch_info(data: &Value) -> WatchInfo {
    let mut lyrics_id = String::new();
    for tab in collect(data, "tabRenderer") {
        if tab.get("unselectable").and_then(Value::as_bool) == Some(true) {
            continue;
        }
        if let Some(bid) =
            dig(tab, &["endpoint", "browseEndpoint", "browseId"]).and_then(Value::as_str)
            && bid.starts_with("MPLYt")
        {
            lyrics_id = bid.to_string();
            break;
        }
    }
    let like_status = collect(data, "likeButtonRenderer")
        .first()
        .and_then(|l| l.get("likeStatus"))
        .and_then(Value::as_str)
        .unwrap_or("")
        .to_string();
    let panel = collect(data, "playlistPanelRenderer").into_iter().next();
    let queue = panel
        .and_then(|p| p.get("contents"))
        .and_then(Value::as_array)
        .map_or_default(|raw| items(raw, 120, false));
    let continuation = panel.map_or_default(continuation_of);
    WatchInfo {
        lyrics_id,
        like_status,
        queue,
        continuation,
    }
}

pub fn parse_queue_page(data: &Value) -> (Vec<Value>, String) {
    let c = dig(data, &["continuationContents", "playlistPanelContinuation"]);
    let raw = c
        .and_then(|v| v.get("contents"))
        .and_then(Value::as_array)
        .map_or(&[][..], Vec::as_slice);
    let tracks = items(raw, 120, false);
    let cont = c.map_or_default(continuation_of);
    (tracks, cont)
}

pub fn parse_queue_entries(data: &Value) -> Vec<Value> {
    let raw: Vec<Value> = data
        .get("queueDatas")
        .and_then(Value::as_array)
        .into_iter()
        .flatten()
        .filter_map(|qd| qd.get("content").cloned())
        .collect();
    items(&raw, 120, false)
}

pub fn parse_lyrics(timed_data: Option<&Value>, plain_data: Option<&Value>) -> Value {
    if let Some(td) = timed_data
        && let Some(timed) = collect(td, "timedLyricsData").into_iter().next()
        && let Some(rows) = timed.get("timedLyricsData").and_then(Value::as_array)
        && !rows.is_empty()
    {
        let mut lines: Vec<(u64, u64, String)> = rows
            .iter()
            .map(|row| {
                let t = dig(row, &["cueRange", "startTimeMilliseconds"])
                    .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                    .unwrap_or(0);
                let end = dig(row, &["cueRange", "endTimeMilliseconds"])
                    .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                    .unwrap_or(0);
                let line = row
                    .get("lyricLine")
                    .and_then(Value::as_str)
                    .unwrap_or("")
                    .to_string();
                (t, end, line)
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
            "source": timed.get("sourceMessage").and_then(Value::as_str).unwrap_or(""),
        });
    }
    if let Some(pd) = plain_data
        && let Some(plain) = collect(pd, "musicDescriptionShelfRenderer")
            .into_iter()
            .next()
    {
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
    let header = collect(data, "activeAccountHeaderRenderer")
        .into_iter()
        .next();
    let name = text(header.and_then(|h| h.get("accountName")));
    let mut email = text(header.and_then(|h| h.get("email")));
    if email.is_empty() {
        email = text(header.and_then(|h| h.get("channelHandle")));
    }
    let avatar = best_thumb(thumbs_of(header.and_then(|h| h.get("accountPhoto"))), 64);
    json!({
        "name": name,
        "email": email,
        "avatar": avatar,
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
        let handle = text(item.get("channelHandle"));
        let avatar = best_thumb(thumbs_of(item.get("accountPhoto")), 64);
        let selected = item
            .get("isSelected")
            .and_then(Value::as_bool)
            .unwrap_or(false);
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
            tokens.iter().find_map(|tok| {
                dig(tok, &["accountSigninToken", "obfuscatedGaiaId"])
                    .or_else(|| dig(tok, &["pageIdToken", "pageId"]))
                    .and_then(Value::as_str)
            })
        })
        .unwrap_or("")
        .to_string();
        let key = format!("{name}:{page_id}");
        if seen.insert(key) {
            out.push(AccountChannel {
                name,
                handle,
                avatar,
                page_id,
                selected,
            });
        }
    }
    out
}

pub fn parse_add_to_playlist(data: &Value) -> Value {
    let mut recent = Vec::new();
    let mut rest = Vec::new();
    let mut seen = HashSet::new();
    for opt in collect(data, "playlistAddToOptionRenderer") {
        let id = opt.get("playlistId").and_then(Value::as_str).unwrap_or("");
        if id.is_empty() || !seen.insert(id.to_string()) {
            continue;
        }
        let mut entry = json!({
            "playlistId": id,
            "title": text(opt.get("title")),
            "count": text(opt.get("shortBylineText")),
        });
        if opt.get("containsSelectedVideos").and_then(Value::as_str) == Some("ALL") {
            entry["hasTrack"] = Value::Bool(true);
        }
        if recent.len() < 4 {
            recent.push(entry);
        } else {
            rest.push(entry);
        }
    }
    recent.extend(rest);
    json!({ "playlists": recent })
}

pub fn parse_playlist_edit_result(res: &Value) -> &'static str {
    let status = res.get("status").and_then(Value::as_str).unwrap_or("");
    if status == "STATUS_SUCCEEDED" {
        return "added";
    }
    if !collect(res, "notificationActionRenderer").is_empty() || status == "STATUS_FAILED" {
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
