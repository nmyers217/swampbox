// agent/parse.js — Modern ES2022+ YouTube Music InnerTube response parser.
// Runs both as native ESM in `node --test` and embedded inside Chromium.

export const SEARCH_FILTERS = {
  songs: "EgWKAQIIAWoKEAkQBRAKEAMQBA%3D%3D",
  videos: "EgWKAQIQAWoKEAkQBRAKEAMQBA%3D%3D",
  albums: "EgWKAQIYAWoKEAkQBRAKEAMQBA%3D%3D",
  artists: "EgWKAQIgAWoKEAkQBRAKEAMQBA%3D%3D",
  playlists: "EgeKAQQoAEABagoQAxAEEAoQCRAF",
};

export const isRadioId = (id) => /^RD/.test(String(id ?? ""));

export function text(node) {
  if (!node) return "";
  if (typeof node === "string") return node;
  if (typeof node.simpleText === "string") return node.simpleText;
  if (typeof node.content === "string") return node.content;
  if (Array.isArray(node.runs)) return node.runs.map((r) => r?.text ?? "").join("");
  return "";
}

function runs(node) {
  return Array.isArray(node?.runs) ? node.runs : [];
}

function dig(obj, path) {
  let cur = obj;
  for (const key of path) {
    if (cur == null || typeof cur !== "object") return undefined;
    cur = cur[key];
  }
  return cur;
}

function collect(obj, key, out = [], depth = 0) {
  if (!obj || typeof obj !== "object" || depth > 18) return out;
  if (Array.isArray(obj)) {
    for (const item of obj) collect(item, key, out, depth + 1);
    return out;
  }
  if (Object.prototype.hasOwnProperty.call(obj, key) && obj[key] != null) {
    out.push(obj[key]);
  }
  for (const val of Object.values(obj)) {
    if (val && typeof val === "object") collect(val, key, out, depth + 1);
  }
  return out;
}

function pageType(browseEndpoint) {
  return (
    dig(browseEndpoint, [
      "browseEndpointContextSupportedConfigs",
      "browseEndpointContextMusicConfig",
      "pageType",
    ]) ?? ""
  );
}

function videoType(watchEndpoint) {
  return (
    dig(watchEndpoint, [
      "watchEndpointMusicSupportedConfigs",
      "watchEndpointMusicConfig",
      "musicVideoType",
    ]) ?? ""
  );
}

function kindOfPage(pt) {
  switch (pt) {
    case "MUSIC_PAGE_TYPE_ALBUM":
      return "album";
    case "MUSIC_PAGE_TYPE_ARTIST":
    case "MUSIC_PAGE_TYPE_USER_CHANNEL":
      return "artist";
    case "MUSIC_PAGE_TYPE_PLAYLIST":
      return "playlist";
    case "MUSIC_PAGE_TYPE_PODCAST_SHOW_DETAIL_PAGE":
      return "podcast";
    default:
      return "";
  }
}

function kindOfVideo(vt) {
  switch (vt) {
    case "MUSIC_VIDEO_TYPE_ATV":
      return "song";
    case "MUSIC_VIDEO_TYPE_OMV":
    case "MUSIC_VIDEO_TYPE_UGC":
      return "video";
    case "MUSIC_VIDEO_TYPE_PODCAST_EPISODE":
      return "episode";
    default:
      return "song";
  }
}

export function sizedImage(rawUrl, px) {
  const url = String(rawUrl ?? "");
  if (!url) return "";
  if (/(googleusercontent\.com|ggpht\.com)/.test(url)) {
    if (/=w\d+-h\d+/.test(url)) {
      return url.replace(/=w\d+-h\d+[^&]*/, `=w${px}-h${px}-l90-rj`);
    }
    if (/=s\d+/.test(url)) {
      return url.replace(/=s\d+[^&]*/, `=s${px}-c-k-c0x00ffffff-no-rj`);
    }
  }
  return url;
}

export function bestThumb(thumbs, px = 240) {
  if (!Array.isArray(thumbs) || thumbs.length === 0) return "";
  const sorted = [...thumbs]
    .filter((t) => t?.url)
    .sort((a, b) => (a.width || 0) - (b.width || 0));
  if (sorted.length === 0) return "";
  const chosen = sorted.find((t) => (t.width || 0) >= px) ?? sorted[sorted.length - 1];
  return sizedImage(chosen.url, px);
}

function thumbsOf(holder) {
  return (
    dig(holder, ["musicThumbnailRenderer", "thumbnail", "thumbnails"]) ??
    dig(holder, ["croppedSquareThumbnailRenderer", "thumbnail", "thumbnails"]) ??
    dig(holder, ["thumbnails"]) ??
    []
  );
}

export function seconds(raw) {
  const s = String(raw ?? "").trim();
  if (!/^\d+(?::\d{2}){1,2}$/.test(s)) return 0;
  return s.split(":").reduce((acc, part) => acc * 60 + Number.parseInt(part, 10), 0);
}

function segments(runList) {
  const out = [];
  let cur = [];
  for (const r of runList) {
    const t = r?.text ?? "";
    if (/^\s*[•·]\s*$/.test(t)) {
      if (cur.length) out.push(cur);
      cur = [];
    } else {
      cur.push(r);
    }
  }
  if (cur.length) out.push(cur);
  return out;
}

function segText(seg) {
  return seg
    .map((r) => r?.text ?? "")
    .join("")
    .trim();
}

function linked(runList, wantKind) {
  const out = [];
  const seen = new Set();
  for (const r of runList) {
    const be = r?.navigationEndpoint?.browseEndpoint;
    if (!be?.browseId) continue;
    if (kindOfPage(pageType(be)) !== wantKind) continue;
    const id = String(be.browseId);
    const name = String(r.text ?? "").trim();
    if (!name || seen.has(id)) continue;
    seen.add(id);
    out.push({ name, id });
  }
  return out;
}

function firstWatchEndpoint(obj) {
  const eps = collect(obj, "watchEndpoint");
  return eps.find((ep) => ep?.videoId) ?? null;
}

/**
 * Strictly prefer real playlist IDs (LM, PL..., OLAK5uy...) over YouTube's RD* radio endpoints.
 */
function firstPlaylistPlay(obj) {
  const eps = [...collect(obj, "watchPlaylistEndpoint"), ...collect(obj, "watchEndpoint")];
  let radioFallback = null;
  for (const ep of eps) {
    if (!ep?.playlistId) continue;
    if (!isRadioId(ep.playlistId)) return ep;
    if (!radioFallback) radioFallback = ep;
  }
  return radioFallback;
}

export function resolvePlaylistId(kind, browseId, playEp) {
  if (playEp?.playlistId && !isRadioId(playEp.playlistId)) {
    return String(playEp.playlistId);
  }
  if (kind === "playlist" && /^VL/.test(String(browseId ?? ""))) {
    return String(browseId).replace(/^VL/, "");
  }
  return playEp?.playlistId ? String(playEp.playlistId) : "";
}

function menuEndpoints(obj) {
  const out = {};
  const menu = obj?.menu;
  if (!menu) return out;
  for (const ep of collect(menu, "watchEndpoint")) {
    if (ep?.playlistId && isRadioId(ep.playlistId)) {
      out.radio = {
        videoId: ep.videoId ?? "",
        playlistId: ep.playlistId,
        params: ep.params ?? "",
      };
      break;
    }
  }
  if (!out.radio) {
    for (const ep of collect(menu, "watchPlaylistEndpoint")) {
      if (ep?.playlistId && isRadioId(ep.playlistId)) {
        out.radio = { playlistId: ep.playlistId, params: ep.params ?? "" };
        break;
      }
    }
  }
  return out;
}

function makeTrack(fields) {
  return {
    kind: fields.kind || "song",
    videoId: fields.videoId || "",
    title: fields.title || "",
    artists: fields.artists || [],
    album: fields.album || null,
    duration: fields.duration || 0,
    thumb: fields.thumb || "",
    playlistId: fields.playlistId || "",
    params: fields.params || "",
    radio: fields.radio || null,
  };
}

export function listItem(r, opts = {}) {
  if (!r) return null;
  const cols = (r.flexColumns ?? []).map(
    (c) => c?.musicResponsiveListItemFlexColumnRenderer?.text,
  );
  const title = text(cols[0]);
  if (!title) return null;

  const rest = [];
  for (let i = 1; i < cols.length; i += 1) {
    const colRuns = runs(cols[i]);
    if (rest.length && colRuns.length) rest.push({ text: " • " });
    rest.push(...colRuns);
  }

  const thumb = bestThumb(thumbsOf(r.thumbnail), opts.thumbPx || 240);
  const nav = r.navigationEndpoint ?? {};
  const be = nav.browseEndpoint;
  if (be?.browseId) {
    const kind = kindOfPage(pageType(be)) || "playlist";
    const segs = segments(rest);
    const play = firstPlaylistPlay(r.overlay) || firstPlaylistPlay(r.menu);
    return {
      kind,
      browseId: String(be.browseId),
      title,
      subtitle: segs.map(segText).filter(Boolean).join(" · "),
      artists: linked(rest, "artist"),
      thumb,
      playlistId: resolvePlaylistId(kind, be.browseId, play),
    };
  }

  const we = firstWatchEndpoint(cols[0]) || firstWatchEndpoint(r.overlay) || null;
  const videoId = dig(r, ["playlistItemData", "videoId"]) || we?.videoId || "";
  if (!videoId) return null;

  const artists = linked(rest, "artist");
  const album = linked(rest, "album")[0] ?? null;
  let dur = 0;
  for (const fc of r.fixedColumns ?? []) {
    const s = seconds(text(fc?.musicResponsiveListItemFixedColumnRenderer?.text));
    if (s) {
      dur = s;
      break;
    }
  }
  const segs2 = segments(rest);
  if (!dur) {
    for (const seg of segs2) {
      const s = seconds(segText(seg));
      if (s) {
        dur = s;
        break;
      }
    }
  }

  if (artists.length === 0) {
    const line = segments(runs(cols[1]));
    const start = opts.flat && line.length > 1 ? 1 : 0;
    for (let k = start; k < line.length; k += 1) {
      const s = segText(line[k]);
      if (!s || seconds(s) || /^\d{4}$/.test(s) || /\d/.test(s)) continue;
      artists.push({ name: s, id: "" });
      break;
    }
  }

  const menu = menuEndpoints(r);
  const rawPl = we?.playlistId ? String(we.playlistId) : "";
  return makeTrack({
    kind: kindOfVideo(videoType(we)),
    videoId: String(videoId),
    title,
    artists,
    album,
    duration: dur,
    thumb,
    playlistId: rawPl,
    params: we?.params ? String(we.params) : "",
    radio: menu.radio || null,
  });
}

export function twoRow(r, opts = {}) {
  if (!r) return null;
  const title = text(r.title);
  if (!title) return null;
  const subRuns = runs(r.subtitle);
  const thumb = bestThumb(thumbsOf(r.thumbnailRenderer), opts.thumbPx || 240);
  const nav = r.navigationEndpoint ?? {};

  if (nav.browseEndpoint?.browseId) {
    const kind = kindOfPage(pageType(nav.browseEndpoint)) || "playlist";
    const play = firstPlaylistPlay(r.thumbnailOverlay) || firstPlaylistPlay(r.menu);
    return {
      kind,
      browseId: String(nav.browseEndpoint.browseId),
      title,
      subtitle: segments(subRuns).map(segText).filter(Boolean).join(" · "),
      artists: linked(subRuns, "artist"),
      thumb,
      playlistId: resolvePlaylistId(kind, nav.browseEndpoint.browseId, play),
    };
  }

  const we = nav.watchEndpoint || firstWatchEndpoint(r.thumbnailOverlay);
  if (we?.videoId) {
    const artists = linked(subRuns, "artist");
    if (artists.length === 0 && subRuns.length) {
      const firstSeg = segments(subRuns).map(segText).filter(Boolean)[0];
      if (firstSeg) artists.push({ name: firstSeg, id: "" });
    }
    return makeTrack({
      kind: kindOfVideo(videoType(we)),
      videoId: String(we.videoId),
      title,
      artists,
      album: linked(subRuns, "album")[0] ?? null,
      thumb,
      playlistId: we.playlistId ? String(we.playlistId) : "",
      params: we.params ? String(we.params) : "",
    });
  }

  const wpe = nav.watchPlaylistEndpoint;
  if (wpe?.playlistId) {
    return {
      kind: "playlist",
      browseId: `VL${wpe.playlistId}`,
      title,
      subtitle: segments(subRuns).map(segText).filter(Boolean).join(" · "),
      artists: [],
      thumb,
      playlistId: String(wpe.playlistId),
    };
  }
  return null;
}

export function panelVideo(raw, opts = {}) {
  if (!raw) return null;
  const r =
    raw.playlistPanelVideoRenderer ??
    dig(raw, [
      "playlistPanelVideoWrapperRenderer",
      "primaryRenderer",
      "playlistPanelVideoRenderer",
    ]) ??
    (raw.videoId ? raw : null);
  if (!r?.videoId) return null;

  const by = runs(r.longBylineText).length ? runs(r.longBylineText) : runs(r.shortBylineText);
  const artists = linked(by, "artist");
  if (artists.length === 0) {
    const first = segments(by).map(segText).filter(Boolean)[0];
    if (first) artists.push({ name: first, id: "" });
  }
  const we = r.navigationEndpoint?.watchEndpoint ?? null;
  return makeTrack({
    kind: kindOfVideo(videoType(we)),
    videoId: String(r.videoId),
    title: text(r.title),
    artists,
    album: linked(by, "album")[0] ?? null,
    duration: seconds(text(r.lengthText)),
    thumb: bestThumb(thumbsOf(r.thumbnail), opts.thumbPx || 120),
    playlistId: we?.playlistId ? String(we.playlistId) : "",
    params: we?.params ? String(we.params) : "",
  });
}

function items(rawList, opts = {}) {
  const out = [];
  for (const row of rawList ?? []) {
    if (!row || typeof row !== "object") continue;
    let parsed = null;
    if (row.musicResponsiveListItemRenderer) {
      parsed = listItem(row.musicResponsiveListItemRenderer, opts);
    } else if (row.musicTwoRowItemRenderer) {
      parsed = twoRow(row.musicTwoRowItemRenderer, opts);
    } else if (row.playlistPanelVideoRenderer || row.playlistPanelVideoWrapperRenderer) {
      parsed = panelVideo(row, opts);
    }
    if (parsed) out.push(parsed);
  }
  return out;
}

function continuationOf(obj) {
  const next = collect(obj, "nextContinuationData");
  if (next[0]?.continuation) return String(next[0].continuation);
  const cmd = collect(obj, "continuationCommand");
  if (cmd[0]?.token) return String(cmd[0].token);
  return "";
}

export function gridToken(data) {
  for (const grid of collect(data, "gridRenderer")) {
    const tok = continuationOf(grid);
    if (tok) return tok;
  }
  return continuationOf(data);
}

export function gridPage(data, opts = {}) {
  const g =
    dig(data, ["continuationContents", "gridContinuation"]) ??
    dig(data, ["continuationContents", "sectionListContinuation"]) ??
    {};
  return {
    items: items(g.contents || g.items || [], opts),
    continuation: continuationOf(g) || continuationOf(data),
  };
}

function topCard(card) {
  if (!card) return null;
  const sub = runs(card.subtitle);
  const thumb = bestThumb(thumbsOf(card.thumbnail), 240);
  const nav = card.onTap ?? dig(card, ["title", "runs", 0, "navigationEndpoint"]) ?? {};

  if (nav.browseEndpoint?.browseId) {
    const kind = kindOfPage(pageType(nav.browseEndpoint)) || "playlist";
    const play = firstPlaylistPlay(card.buttons);
    return {
      kind,
      browseId: String(nav.browseEndpoint.browseId),
      title: text(card.title),
      subtitle: segments(sub).map(segText).filter(Boolean).join(" · "),
      artists: linked(sub, "artist"),
      thumb,
      playlistId: resolvePlaylistId(kind, nav.browseEndpoint.browseId, play),
    };
  }
  const we = nav.watchEndpoint || firstWatchEndpoint(card.buttons);
  if (we?.videoId) {
    return makeTrack({
      kind: kindOfVideo(videoType(we)),
      videoId: String(we.videoId),
      title: text(card.title),
      artists: linked(sub, "artist"),
      album: linked(sub, "album")[0] ?? null,
      thumb,
      playlistId: we.playlistId ? String(we.playlistId) : "",
    });
  }
  return null;
}

export function parseSearch(data, opts = {}) {
  const out = {
    top: null,
    songs: [],
    videos: [],
    albums: [],
    artists: [],
    playlists: [],
    all: [],
    continuation: "",
  };
  const seen = new Set();

  const push = (item) => {
    if (!item) return;
    const key = `${item.kind}:${item.videoId || item.browseId}`;
    if (seen.has(key)) return;
    seen.add(key);
    out.all.push(item);
    switch (item.kind) {
      case "song":
      case "episode":
        out.songs.push(item);
        break;
      case "video":
        out.videos.push(item);
        break;
      case "album":
        out.albums.push(item);
        break;
      case "artist":
        out.artists.push(item);
        break;
      case "playlist":
      case "podcast":
        out.playlists.push(item);
        break;
      default:
        break;
    }
  };

  for (const card of collect(data, "musicCardShelfRenderer")) {
    const top = topCard(card);
    if (top && !out.top) out.top = top;
    for (const item of items(card.contents || [], { thumbPx: 120, flat: true })) {
      if (top?.kind === "artist" && item.videoId && !item.artists.length) {
        item.artists = [{ name: top.title, id: top.browseId }];
      }
      push(item);
    }
  }

  for (const shelf of collect(data, "musicShelfRenderer")) {
    for (const item of items(shelf.contents || [], { thumbPx: 120, flat: !opts.filter })) {
      push(item);
    }
    if (!out.continuation) out.continuation = continuationOf(shelf);
  }
  if (!out.continuation) out.continuation = continuationOf(data);
  return out;
}

export function parseSuggestions(data) {
  const out = [];
  const seen = new Set();
  for (const s of collect(data, "searchSuggestionRenderer")) {
    const q = text(s.suggestion) || dig(s, ["navigationEndpoint", "searchEndpoint", "query"]) || "";
    if (q && !seen.has(q)) {
      seen.add(q);
      out.push(q);
    }
  }
  return out;
}

function moreEndpoint(obj) {
  const be =
    dig(obj, ["moreContentButton", "buttonRenderer", "navigationEndpoint", "browseEndpoint"]) ??
    dig(obj, ["bottomEndpoint", "browseEndpoint"]) ??
    dig(obj, ["header", "musicCarouselShelfBasicHeaderRenderer", "moreContentButton", "buttonRenderer", "navigationEndpoint", "browseEndpoint"]) ??
    null;
  return be?.browseId ? { browseId: String(be.browseId), params: be.params ? String(be.params) : "" } : null;
}

export function sections(data, opts = {}) {
  const out = [];
  const list = collect(data, "sectionListRenderer")[0] ?? dig(data, ["continuationContents", "sectionListContinuation"]) ?? null;
  const contents = list?.contents ?? [];

  for (const c of contents) {
    if (c.musicCarouselShelfRenderer) {
      const sh = c.musicCarouselShelfRenderer;
      const title = text(dig(sh, ["header", "musicCarouselShelfBasicHeaderRenderer", "title"]));
      const rows = items(sh.contents || [], opts);
      if (rows.length) out.push({ title, items: rows, more: moreEndpoint(sh) });
    } else if (c.musicShelfRenderer) {
      const sh = c.musicShelfRenderer;
      const title = text(sh.title);
      const rows = items(sh.contents || [], opts);
      if (rows.length) out.push({ title, items: rows, more: moreEndpoint(sh) });
    } else if (c.gridRenderer) {
      const g = c.gridRenderer;
      const title = text(dig(g, ["header", "gridHeaderRenderer", "title"]));
      const rows = items(g.items || [], opts);
      if (rows.length) out.push({ title, items: rows, more: null });
    }
  }
  return out;
}

function responsiveHeader(data) {
  return (
    collect(data, "musicResponsiveHeaderRenderer")[0] ??
    collect(data, "musicEditablePlaylistDetailHeaderRenderer")[0]?.header
      ?.musicResponsiveHeaderRenderer ??
    collect(data, "musicDetailHeaderRenderer")[0] ??
    null
  );
}

export function album(data) {
  const h = responsiveHeader(data) ?? {};
  const strap = runs(h.straplineTextOne);
  let artists = linked(strap, "artist");
  if (!artists.length && strap.length) {
    artists = [{ name: text(h.straplineTextOne), id: "" }];
  }
  const play = firstPlaylistPlay(h.buttons);
  const thumb = bestThumb(thumbsOf(h.thumbnail), 544);
  const shelf =
    collect(data, "musicShelfRenderer")[0] ??
    collect(data, "musicPlaylistShelfRenderer")[0] ??
    {};
  const tracks = items(shelf.contents || [], { thumbPx: 120 });
  let playlistId = play?.playlistId && !isRadioId(play.playlistId) ? String(play.playlistId) : "";
  for (const t of tracks) {
    if (!t.artists.length) t.artists = artists;
    if (!t.thumb) t.thumb = sizedImage(thumb, 120);
    if (!t.album) t.album = { name: text(h.title), id: "" };
    if (!playlistId && t.playlistId && !isRadioId(t.playlistId)) playlistId = t.playlistId;
  }
  if (!playlistId && play?.playlistId) playlistId = String(play.playlistId);
  return {
    kind: "album",
    title: text(h.title),
    subtitle: segments(runs(h.subtitle)).map(segText).filter(Boolean).join(" · "),
    artists,
    thumb,
    playlistId,
    tracks,
  };
}

export function playlist(data, browseId = "") {
  const h = responsiveHeader(data) ?? {};
  const shelf =
    collect(data, "musicPlaylistShelfRenderer")[0] ??
    collect(data, "musicShelfRenderer")[0] ??
    null;

  let rows = shelf?.contents ?? [];
  if (!shelf) {
    const appended = collect(data, "continuationItems");
    rows =
      appended[0] ??
      dig(data, ["continuationContents", "musicPlaylistShelfContinuation", "contents"]) ??
      [];
  }
  const tracks = items(rows, { thumbPx: 120 });
  const play = firstPlaylistPlay(h.buttons);

  // Extract explicit radio endpoint if present on header buttons, without shadowing real playlistId.
  let radio = null;
  for (const ep of [...collect(h.buttons, "watchPlaylistEndpoint"), ...collect(h.buttons, "watchEndpoint")]) {
    if (ep?.playlistId && isRadioId(ep.playlistId)) {
      radio = {
        videoId: ep.videoId ?? "",
        playlistId: String(ep.playlistId),
        params: ep.params ?? "",
      };
      break;
    }
  }

  let playlistId =
    play?.playlistId && !isRadioId(play.playlistId) ? String(play.playlistId) : "";
  if (!playlistId && shelf?.playlistId && !isRadioId(shelf.playlistId)) {
    playlistId = String(shelf.playlistId);
  }
  if (!playlistId) {
    const found = tracks.find((t) => t.playlistId && !isRadioId(t.playlistId));
    if (found) playlistId = found.playlistId;
  }
  if (!playlistId && /^VL/.test(String(browseId))) {
    playlistId = String(browseId).replace(/^VL/, "");
  }
  if (!playlistId && play?.playlistId) playlistId = String(play.playlistId);

  if (playlistId && !isRadioId(playlistId)) {
    for (const t of tracks) {
      if (!t.playlistId || isRadioId(t.playlistId)) t.playlistId = playlistId;
    }
  }

  const author =
    text(h.straplineTextOne) ||
    String(dig(h, ["facepile", "avatarStackViewModel", "text", "content"]) ?? "");

  return {
    kind: "playlist",
    title: text(h.title),
    subtitle: segments(runs(h.secondSubtitle || h.subtitle)).map(segText).filter(Boolean).join(" · "),
    author,
    thumb: bestThumb(thumbsOf(h.thumbnail), 544),
    playlistId,
    radio,
    tracks,
    continuation: continuationOf(shelf || data),
  };
}

export function artist(data) {
  const h =
    collect(data, "musicImmersiveHeaderRenderer")[0] ??
    collect(data, "musicVisualHeaderRenderer")[0] ??
    responsiveHeader(data) ??
    {};
  const shuffle = dig(h, ["playButton", "buttonRenderer", "navigationEndpoint", "watchEndpoint"]) ?? null;
  const radio =
    dig(h, ["startRadioButton", "buttonRenderer", "navigationEndpoint", "watchEndpoint"]) ??
    dig(h, ["startRadioButton", "buttonRenderer", "navigationEndpoint", "watchPlaylistEndpoint"]) ??
    null;

  return {
    kind: "artist",
    title: text(h.title),
    subtitle:
      text(h.monthlyListenerCount) ||
      text(dig(h, ["subscriptionButton", "subscribeButtonRenderer", "subscriberCountText"])),
    thumb: bestThumb(thumbsOf(h.thumbnail), 544),
    shuffle: shuffle?.playlistId
      ? { videoId: shuffle.videoId ?? "", playlistId: shuffle.playlistId, params: shuffle.params ?? "" }
      : null,
    radio: radio?.playlistId
      ? { videoId: radio.videoId ?? "", playlistId: radio.playlistId, params: radio.params ?? "" }
      : null,
    sections: sections(data, { thumbPx: 240 }),
  };
}

export function browseKind(id) {
  const s = String(id ?? "");
  if (/^MPRE/.test(s)) return "album";
  if (/^(UC|MPLA)/.test(s)) return "artist";
  if (/^VL/.test(s)) return "playlist";
  return "sections";
}

export function browse(id, data) {
  const kind = browseKind(id);
  if (kind === "album") return album(data);
  if (kind === "artist") return artist(data);
  if (kind === "playlist") return playlist(data, id);
  const h = responsiveHeader(data);
  return {
    kind: "page",
    title: h ? text(h.title) : "",
    sections: sections(data, { thumbPx: 240 }),
  };
}

export function watchInfo(data) {
  let lyricsId = "";
  let relatedId = "";
  for (const tab of collect(data, "tabRenderer")) {
    const be = dig(tab, ["endpoint", "browseEndpoint"]);
    if (!be?.browseId || tab.unselectable) continue;
    if (/^MPLYt/.test(be.browseId)) lyricsId = String(be.browseId);
    else if (/^MPTRt/.test(be.browseId)) relatedId = String(be.browseId);
  }
  const likes = collect(data, "likeButtonRenderer");
  const likeStatus = likes[0]?.likeStatus ? String(likes[0].likeStatus) : "";
  const panel = collect(data, "playlistPanelRenderer")[0];
  const queue = items(panel?.contents ?? [], { thumbPx: 120 });
  return { lyricsId, relatedId, likeStatus, queue };
}

export function parseLyrics(timedData, plainData) {
  const out = { kind: "none", lines: [], text: "", source: "" };
  const timed = collect(timedData, "timedLyricsData")[0];
  if (timed && Array.isArray(timed.timedLyricsData) && timed.timedLyricsData.length) {
    out.kind = "timed";
    out.lines = timed.timedLyricsData
      .map((row) => ({
        t: Number(dig(row, ["cueRange", "startTimeMilliseconds"])) || 0,
        end: Number(dig(row, ["cueRange", "endTimeMilliseconds"])) || 0,
        text: String(row.lyricLine ?? ""),
      }))
      .sort((a, b) => a.t - b.t);
    out.source = String(timed.sourceMessage ?? "");
    return out;
  }
  const plain = collect(plainData, "musicDescriptionShelfRenderer")[0];
  if (plain) {
    const body = text(plain.description);
    if (body) {
      out.kind = "plain";
      out.text = body;
      out.source = text(plain.footer);
    }
  }
  return out;
}

export function queueEntries(data) {
  const out = [];
  for (const qd of data?.queueDatas ?? []) {
    if (qd?.content) out.push(qd.content);
  }
  return out;
}

export function queuePage(data) {
  const c = dig(data, ["continuationContents", "playlistPanelContinuation"]) ?? {};
  const entries = (c.contents ?? []).filter(
    (e) => e && (e.playlistPanelVideoRenderer || e.playlistPanelVideoWrapperRenderer),
  );
  return { entries, continuation: continuationOf(c) };
}

export function accountInfo(data) {
  const header = collect(data, "activeAccountHeaderRenderer")[0] ?? {};
  return {
    name: text(header.accountName),
    email: text(header.email) || text(header.channelHandle),
    avatar: bestThumb(thumbsOf(header.accountPhoto), 64),
  };
}

export function addToPlaylist(data) {
  const recent = [];
  const rest = [];
  const seen = new Set();
  for (const opt of collect(data, "playlistAddToOptionRenderer")) {
    const id = String(opt.playlistId ?? "");
    if (!id || seen.has(id)) continue;
    seen.add(id);
    const entry = {
      playlistId: id,
      title: text(opt.title),
      count: text(opt.shortBylineText),
    };
    if (opt.containsSelectedVideos === "ALL") entry.hasTrack = true;
    if (recent.length < 4) recent.push(entry);
    else rest.push(entry);
  }
  return { playlists: [...recent, ...rest] };
}

export function playlistEditResult(res) {
  if (!res) return "failed";
  if (res.status === "STATUS_SUCCEEDED") return "added";
  const hasForceToast = collect(res, "notificationActionRenderer").length > 0;
  return hasForceToast || res.status === "STATUS_FAILED" ? "duplicate" : "failed";
}
