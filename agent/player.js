// agent/player.js — YouTube Music player state, queue management, ad skipping, and RPC operations.

import {
  SEARCH_FILTERS,
  accountInfo,
  addToPlaylist,
  browse,
  gridPage,
  gridToken,
  panelVideo,
  parseLyrics,
  parseSearch,
  parseSuggestions,
  playlistEditResult,
  queueEntries,
  queuePage,
  watchInfo,
} from "./parse.js";
import {
  accountScopeKey,
  agentFail,
  delegatedSessionId,
  innertube,
  isPremium,
  isSignedIn,
} from "./innertube.js";

const LIBRARY_BROWSE_IDS = {
  playlists: "FEmusic_liked_playlists",
  songs: "VLLM",
  albums: "FEmusic_liked_albums",
  artists: "FEmusic_library_corpus_track_artists",
  history: "FEmusic_history",
};

const LIBRARY_PAGING_BUDGET_MS = 30_000;

export function createPlayerRuntime({ version, emit, eq, onSchedule }) {
  let queueVersion = 0;
  let mismatchSince = 0;
  let likeCache = Object.create(null);
  let likeSession = "";
  let likeRead = null;
  let likeWrites = 0;
  let likeRevision = 0;
  let stopped = false;

  const app = () => document.querySelector("ytmusic-app");
  const store = () => {
    const s = app()?.queue?.store;
    return s && typeof s.getState === "function" && typeof s.dispatch === "function" ? s : null;
  };
  const appState = () => {
    try {
      return store()?.getState() ?? null;
    } catch {
      return null;
    }
  };
  const player = () => {
    const p = document.getElementById("movie_player");
    return p && typeof p.getPlayerState === "function" ? p : null;
  };
  const video = () =>
    document.getElementById("movie_player")?.querySelector("video") ??
    document.querySelector("video");

  const needStore = () => store() ?? agentFail("no-queue");
  const needPlayer = () => player() ?? agentFail("no-player");
  const needSignIn = () => {
    if (!isSignedIn()) agentFail("not-signed-in", "Sign in required");
  };

  const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

  function isElementVisible(el) {
    if (!el) return false;
    if (el.offsetParent !== null) return true;
    return typeof el.getClientRects === "function" && el.getClientRects().length > 0;
  }

  function findAdSkipButton() {
    const buttons = document.querySelectorAll(
      ".ytp-ad-skip-button, .ytp-skip-ad-button, .ytp-ad-skip-button-modern, " +
        "[class*='ad-skip-button' i], [class*='skip-ad-button' i], [class*='skip-button' i]",
    );
    for (const btn of buttons) {
      if (isElementVisible(btn)) return btn;
    }
    return null;
  }

  function pressSkip(btn) {
    if (typeof btn.click === "function") btn.click();
    const v = video();
    if (v && Number.isFinite(v.duration) && v.duration > 0) {
      v.currentTime = v.duration;
    }
    onSchedule(false);
  }

  function autoSkipAd() {
    const ps = appState()?.player ?? {};
    if (!ps.adPlaying) return;
    const btn = findAdSkipButton();
    if (btn) {
      pressSkip(btn);
      return;
    }
    onSchedule(false);
  }

  function playingId() {
    const p = player();
    return String(p?.getVideoData?.()?.video_id ?? "");
  }

  function currentEntry(q) {
    if (!q || !Array.isArray(q.items)) return null;
    const raw = q.selectedItemIndex >= 0 ? q.items[q.selectedItemIndex] : null;
    return raw ? panelVideo(raw, { thumbPx: 544 }) : null;
  }

  function playingEntryIndex(q, vid) {
    if (!q || !Array.isArray(q.items)) return -1;
    return q.items.findIndex((item) => panelVideo(item)?.videoId === vid);
  }

  function alignSelection(idx) {
    const s = store();
    if (!s) return;
    mismatchSince = 0;
    if (s.getState().queue.selectedItemIndex !== idx) {
      s.dispatch({ type: "SET_INDEX", payload: idx });
    }
  }

  function syncTrackLike(videoId) {
    const scope = accountScopeKey();
    if (scope !== likeSession) {
      likeSession = scope;
      likeCache = Object.create(null);
      likeRead = null;
    }
    if (stopped || !scope || !videoId || likeWrites > 0) return;
    if (likeRead && likeRead.videoId === videoId && Date.now() - likeRead.started < 30_000) return;

    const req = { videoId, started: Date.now(), revision: likeRevision };
    likeRead = req;
    innertube("next", { videoId, isAudioOnly: true })
      .then((data) => {
        if (
          stopped ||
          likeRead !== req ||
          accountScopeKey() !== scope ||
          req.revision !== likeRevision
        ) {
          return;
        }
        const status = watchInfo(data).likeStatus;
        if (["LIKE", "DISLIKE", "INDIFFERENT"].includes(status)) {
          likeCache[videoId] = status;
          onSchedule(false);
        }
      })
      .catch(() => {});
  }

  function likeOf(st, videoId) {
    if (!videoId) return "INDIFFERENT";
    const fromStore = st?.likeStatus?.videos?.[videoId];
    return String((accountScopeKey() === likeSession && likeCache[videoId]) || fromStore || "INDIFFERENT");
  }

  function audioItag(p) {
    try {
      const codecs = String(p?.getStatsForNerds?.()?.codecs ?? "");
      const m = codecs.match(/(opus|mp4a[\w.]*)\s*\((\d+)\)/i);
      return m ? m[2] : "";
    } catch {
      return "";
    }
  }

  function continuationOf(a) {
    const c = a?.queue?.continuation;
    return typeof c === "string" ? c : "";
  }

  function snapshot() {
    const p = player();
    const v = video();
    const st = appState() ?? {};
    const ps = st.player ?? {};
    const q = st.queue ?? {};
    const data = p?.getVideoData?.() ?? {};
    let cur = currentEntry(q);
    const videoId = String(data.video_id || cur?.videoId || "");

    if (videoId && (!cur || cur.videoId !== videoId)) {
      const idx = playingEntryIndex(q, videoId);
      if (idx >= 0) {
        cur = panelVideo(q.items[idx], { thumbPx: 544 });
        if (!mismatchSince) mismatchSince = Date.now();
        else if (Date.now() - mismatchSince > 2000) alignSelection(idx);
      }
    } else {
      mismatchSince = 0;
    }

    const ytState = p ? p.getPlayerState() : -1;
    const ad = Boolean(ps.adPlaying);
    const playing = ad ? Boolean(v && !v.paused) : ytState === 1;
    const matches = Boolean(cur && cur.videoId === videoId);
    const itemCount = Array.isArray(q.items) ? q.items.length : 0;
    const automixCount = Array.isArray(q.automixItems) ? q.automixItems.length : 0;
    const artists = matches
      ? cur.artists
      : data.author
        ? [{ name: String(data.author), id: "" }]
        : [];
    const artist = artists.map((a) => a.name).join(", ");
    const like = likeOf(st, videoId);
    const state = !videoId
      ? "idle"
      : ad
        ? "ad"
        : playing
          ? "playing"
          : ytState === 3
            ? "buffering"
            : ytState === 0
              ? "ended"
              : "paused";

    return {
      state,
      videoId,
      title: String((matches && cur.title) || data.title || ""),
      artist,
      artists,
      album: matches ? cur.album : null,
      thumb:
        matches && cur.thumb
          ? cur.thumb
          : videoId
            ? `https://i.ytimg.com/vi/${videoId}/mqdefault.jpg`
            : "",
      kind: matches ? cur.kind : "song",
      duration:
        p && !ad
          ? matches && Number(cur.duration) > 0
            ? Number(cur.duration)
            : Math.max(0, Number(p.getDuration()) || 0)
          : 0,
      position: p && !ad ? Math.max(0, Number(p.getCurrentTime()) || 0) : 0,
      at: Date.now(),
      timestampMs: Date.now(),
      playing,
      buffering: ytState === 3,
      ended: ytState === 0,
      ad,
      adPosition: ad && v ? Math.max(0, Number(v.currentTime) || 0) : 0,
      adDuration: ad && v && Number.isFinite(v.duration) ? Math.max(0, Number(v.duration) || 0) : 0,
      adSkippable: ad && Boolean(findAdSkipButton()),
      volume: p?.getVolume ? Math.round(Number(p.getVolume()) || 0) : 100,
      muted: Boolean(p?.isMuted?.()),
      repeat: String(q.repeatMode || "NONE"),
      shuffle: Boolean(q.shuffleEnabled),
      shuffled: Boolean(q.shuffleEnabled),
      like,
      likeStatus: like,
      audioItag: ad ? "" : audioItag(p),
      quality: ad ? "" : audioItag(p),
      index: typeof q.selectedItemIndex === "number" ? q.selectedItemIndex : -1,
      queueIndex: typeof q.selectedItemIndex === "number" ? q.selectedItemIndex : -1,
      queueLength: itemCount,
      canNext: (q.selectedItemIndex || 0) < itemCount - 1 || automixCount > 0,
      canPrev: videoId !== "",
    };
  }

  function accountSnapshot() {
    return {
      signedIn: isSignedIn(),
      premium: isPremium(),
      host: location.hostname,
      path: location.pathname,
      delegatedSessionId: delegatedSessionId(),
    };
  }

  function queueModel() {
    const q = appState()?.queue;
    if (!q) {
      return { items: [], automix: [], index: -1, more: false, version: queueVersion };
    }
    const mapList = (list) =>
      (list ?? [])
        .map((entry, idx) => {
          const parsed = panelVideo(entry, { thumbPx: 120 });
          if (parsed) parsed.queueIndex = idx;
          return parsed;
        })
        .filter(Boolean);

    return {
      items: mapList(q.items),
      automix: mapList(q.automixItems),
      index: typeof q.selectedItemIndex === "number" ? q.selectedItemIndex : -1,
      more: continuationOf(app()) !== "",
      version: queueVersion,
    };
  }

  function navigate(endpoint) {
    const a = app() ?? agentFail("no-app");
    a.dispatchEvent(
      new CustomEvent("yt-navigate", { bubbles: true, composed: true, detail: { endpoint } }),
    );
  }

  async function landed(before, wanted, waitMs) {
    const deadline = Date.now() + waitMs;
    while (Date.now() < deadline) {
      await sleep(100);
      const vid = playingId();
      const q = appState()?.queue;
      if (wanted && vid === wanted) return true;
      if (!wanted && q && q.items !== before.items) return true;
      if (!wanted && location.href !== before.href) return true;
    }
    return false;
  }

  async function play(args) {
    let endpoint;
    const wanted = args.videoId || "";
    if (args.videoId) {
      endpoint = { watchEndpoint: { videoId: args.videoId } };
      if (args.playlistId) endpoint.watchEndpoint.playlistId = args.playlistId;
      if (args.params) endpoint.watchEndpoint.params = args.params;
      if (typeof args.index === "number") endpoint.watchEndpoint.index = args.index;
    } else if (args.playlistId) {
      endpoint = { watchPlaylistEndpoint: { playlistId: args.playlistId } };
      if (args.params) endpoint.watchPlaylistEndpoint.params = args.params;
    } else {
      agentFail("bad-args", "play requires videoId or playlistId");
    }

    const st = appState();
    if (args.videoId && args.playlistId && typeof args.index !== "number") {
      const hit = (st?.queue?.items ?? []).find((entry) => {
        const parsed = panelVideo(entry);
        return parsed?.videoId === args.videoId && parsed?.playlistId === args.playlistId;
      });
      const a = app();
      if (hit && typeof a?.queue?.selectQueueItem === "function") {
        a.queue.selectQueueItem(hit);
        return { landed: "queue" };
      }
    }

    const before = { items: st?.queue?.items ?? null, href: location.href };
    navigate(endpoint);
    if (await landed(before, wanted, wanted ? 4000 : 10_000)) {
      if (args.shuffle && typeof app()?.queue?.shuffle === "function") {
        setTimeout(() => {
          try {
            app()?.queue?.shuffle();
          } catch {
            /* ignore */
          }
        }, 400);
      }
      return { landed: "app" };
    }

    const qs = new URLSearchParams();
    if (args.videoId) qs.set("v", args.videoId);
    if (args.playlistId) qs.set("list", args.playlistId);
    location.assign(`/watch?${qs.toString()}`);
    return { landed: "reload" };
  }

  function keepSelection(s, vid) {
    const q = s.getState().queue;
    const idx = (q.items ?? []).findIndex((e) => panelVideo(e)?.videoId === vid);
    if (idx >= 0 && idx !== q.selectedItemIndex) {
      s.dispatch({ type: "SET_INDEX", payload: idx });
    }
  }

  async function queueAdd(args) {
    const s = needStore();
    const ids = Array.isArray(args.videoIds)
      ? args.videoIds
      : args.videoId
        ? [args.videoId]
        : [];
    const body = ids.length ? { videoIds: ids } : { playlistId: args.playlistId };
    const res = await innertube("music/get_queue", body);
    const entries = queueEntries(res);
    if (!entries.length) agentFail("not-found", "no queue entries returned");

    const q = s.getState().queue;
    const before = q.items.length;
    const playNext = args.mode === "next" || Boolean(args.next);
    const index = playNext ? Math.min(before, (q.selectedItemIndex || 0) + 1) : before;
    const currentVid = playingId();

    s.dispatch({
      type: "ADD_ITEMS",
      payload: {
        items: entries,
        index,
        nextQueueItemId: q.nextQueueItemId,
        shouldAssignIds: true,
      },
    });
    keepSelection(s, currentVid);
    onSchedule(false);
    return { added: entries.length, index };
  }

  async function queueMore() {
    const s = needStore();
    const a = app();
    const svc = a?.queue;
    if (!svc) agentFail("no-queue");

    const token = continuationOf(a);
    if (!token) return { added: 0, more: false };
    if (svc.pendingFetchItemsRequest) return { added: 0, more: true };

    let cancelled = false;
    let finish;
    const pending = new Promise((resolve) => {
      finish = resolve;
    });
    pending.cancel = () => {
      cancelled = true;
    };
    svc.pendingFetchItemsRequest = pending;

    try {
      const res = await innertube("next", {
        continuation: token,
        enablePersistentPlaylistPanel: true,
        isAudioOnly: true,
      });
      const page = queuePage(res);
      if (cancelled || continuationOf(a) !== token) {
        return { added: 0, more: continuationOf(a) !== "" };
      }
      const q = s.getState().queue;
      svc.continuation = page.continuation || undefined;
      if (page.entries.length) {
        if ((q.automixItems?.length ?? 0) > 0 || q.hasShownAutoplay === true) {
          s.dispatch({
            type: "ADD_AUTOMIX_ITEMS",
            payload: {
              automixItems: page.entries,
              nextQueueItemId: q.nextQueueItemId,
              shouldAssignIds: true,
            },
          });
        } else {
          s.dispatch({
            type: "ADD_ITEMS",
            payload: {
              items: page.entries,
              index: q.items.length,
              nextQueueItemId: q.nextQueueItemId,
              shouldAssignIds: true,
            },
          });
        }
      }
      onSchedule(false);
      return { added: page.entries.length, more: page.continuation !== "" };
    } finally {
      if (svc.pendingFetchItemsRequest === pending) svc.pendingFetchItemsRequest = null;
      finish();
    }
  }

  function isPlayerPlaying(p = player(), v = video()) {
    const st = p?.getPlayerState?.();
    return st === 1 || Boolean(v && !v.paused && !v.ended && v.readyState > 0);
  }

  function isPlayerBuffering(p = player()) {
    return p?.getPlayerState?.() === 3;
  }

  function clickPlayerBarPlay() {
    const bar = document.querySelector("ytmusic-player-bar");
    if (!bar) return false;
    const btn =
      bar.querySelector("#play-pause-button button") ||
      bar.querySelector("#play-pause-button") ||
      bar.querySelector(".play-pause-button");
    if (!btn || typeof btn.click !== "function") return false;
    const label = String(
      btn.getAttribute?.("aria-label") || btn.getAttribute?.("title") || "",
    ).toLowerCase();
    // Never click if the button is already showing Pause.
    if (label.includes("pause")) return false;
    btn.click();
    return true;
  }

  async function waitForHydration(waitMs) {
    const deadline = Date.now() + waitMs;
    let queueReadyAt = 0;
    while (Date.now() < deadline) {
      if (playingId()) return true;
      const hasQueue = (appState()?.queue?.items?.length ?? 0) > 0;
      if (hasQueue) {
        if (!queueReadyAt) queueReadyAt = Date.now();
        // Give #movie_player a short grace window to cue after queue.store hydrates.
        if (Date.now() - queueReadyAt >= 600) return true;
      }
      await sleep(100);
    }
    return Boolean(playingId() || (appState()?.queue?.items?.length ?? 0) > 0);
  }

  async function waitUntilPlaying(waitMs, allowBufferingExtendMs = 2000) {
    let deadline = Date.now() + waitMs;
    let extendedForBuffering = false;
    while (Date.now() < deadline) {
      if (isPlayerPlaying()) return true;
      if (isPlayerBuffering() && !extendedForBuffering) {
        extendedForBuffering = true;
        deadline = Math.max(deadline, Date.now() + allowBufferingExtendMs);
      }
      await sleep(100);
    }
    return isPlayerPlaying() || isPlayerBuffering();
  }

  function kickPlay(p, { useBarButton = false } = {}) {
    eq.resume?.();
    if (useBarButton && clickPlayerBarPlay()) return;
    if (typeof p?.playVideo === "function") p.playVideo();
    const v = video();
    if (v && v.paused && v.readyState >= 2 && typeof v.play === "function") {
      v.play().catch(() => {});
    }
  }

  function maybeRestorePosition(resume) {
    const pos = Number(resume?.position) || 0;
    if (!resume?.videoId || pos <= 2) return;
    if (playingId() !== resume.videoId) return;
    const p = player();
    if (!p || typeof p.seekTo !== "function") return;
    const cur = Number(p.getCurrentTime?.()) || 0;
    const dur = Number(p.getDuration?.()) || 0;
    if (cur < 2 && (dur === 0 || pos < dur - 2)) {
      p.seekTo(pos, true);
    }
  }

  async function resumeOrPlay(args) {
    const p = needPlayer();
    const v = video();
    if (isPlayerPlaying(p, v)) {
      eq.resume?.();
      return;
    }

    const ytState = p.getPlayerState();
    const cold =
      Boolean(args.coldWake) ||
      Boolean(args.resume) ||
      !playingId() ||
      ytState === -1 ||
      ytState === 5;

    // Fast path: already-running player paused normally with a loaded video.
    if (!cold) {
      eq.resume?.();
      p.playVideo();
      return;
    }

    // 1) Wait for YouTube Music to finish hydrating its persistent queue & #movie_player.
    if (!playingId()) {
      await waitForHydration(3500);
    }

    // 2) If #movie_player has a video loaded, start playback and verify it actually takes.
    if (playingId()) {
      kickPlay(p, { useBarButton: false });
      if (await waitUntilPlaying(1200)) return;

      // YouTube Music can ignore or re-cue the first playVideo() during cold boot.
      if (!isPlayerPlaying() && !isPlayerBuffering()) {
        kickPlay(p, { useBarButton: true });
        if (await waitUntilPlaying(1500)) return;
      }
      if (!isPlayerPlaying() && !isPlayerBuffering()) {
        kickPlay(p, { useBarButton: false });
        if (await waitUntilPlaying(1500)) return;
      }
    }

    // 3) If queue hydrated into store without loading #movie_player, trigger player-bar
    //    Play or select the current queue entry directly.
    if (!isPlayerPlaying() && !isPlayerBuffering()) {
      const q = appState()?.queue;
      const items = q?.items ?? [];
      if (items.length > 0) {
        if (!playingId()) {
          clickPlayerBarPlay();
          if (await waitUntilPlaying(1500)) return;
        }
        if (!isPlayerPlaying() && !isPlayerBuffering()) {
          const idx =
            q.selectedItemIndex >= 0 && q.selectedItemIndex < items.length
              ? q.selectedItemIndex
              : 0;
          const entry = items[idx];
          if (entry && typeof app()?.queue?.selectQueueItem === "function") {
            app().queue.selectQueueItem(entry);
            await waitUntilPlaying(2000);
            if (!isPlayerPlaying() && !isPlayerBuffering() && playingId()) {
              kickPlay(p, { useBarButton: false });
              await waitUntilPlaying(1500);
            }
            if (isPlayerPlaying() || isPlayerBuffering()) {
              maybeRestorePosition(args.resume);
              return;
            }
          }
        }
      }
    }

    // 4) Final fallback: replay the pre-sleep track from daemon's resume hint.
    if (!isPlayerPlaying() && !isPlayerBuffering() && args.resume?.videoId) {
      await play({
        videoId: args.resume.videoId,
        playlistId: args.resume.playlistId || undefined,
        params: args.resume.params || undefined,
      });
      await waitUntilPlaying(2000);
      if (!isPlayerPlaying() && !isPlayerBuffering() && playingId()) {
        kickPlay(p, { useBarButton: false });
        await waitUntilPlaying(1500);
      }
      maybeRestorePosition(args.resume);
    }
  }

  const ops = {
    ping: () => ({ version, host: location.hostname }),
    state: () => ({ player: snapshot(), account: accountSnapshot(), queueVersion }),

    async transport(args) {
      const p = needPlayer();
      const v = video();
      switch (args.action) {
        case "play":
          await resumeOrPlay(args);
          break;
        case "pause":
          p.pauseVideo();
          break;
        case "toggle":
          if (isPlayerPlaying(p, v)) p.pauseVideo();
          else await resumeOrPlay(args);
          break;
        case "next":
          if (!playingId()) await waitForHydration(3500);
          p.nextVideo();
          break;
        case "previous":
          if (!playingId()) await waitForHydration(3500);
          if ((Number(p.getCurrentTime()) || 0) > 5) p.seekTo(0, true);
          else p.previousVideo();
          break;
        default:
          agentFail("bad-args", "invalid transport action");
      }
      onSchedule(false);
      return { done: true };
    },

    seek(args) {
      const p = needPlayer();
      const dur = Number(p.getDuration()) || 0;
      const t = Math.max(0, Math.min(args.seconds, dur > 1 ? dur - 1 : args.seconds));
      p.seekTo(t, true);
      onSchedule(true);
      return { position: t };
    },

    volume(args) {
      const p = needPlayer();
      const s = store();
      p.setVolume(args.level);
      s?.dispatch({ type: "SET_VOLUME", payload: args.level });
      if (args.level > 0 && p.isMuted?.()) {
        p.unMute();
        s?.dispatch({ type: "SET_MUTED", payload: false });
      }
      onSchedule(false);
      return { volume: Math.round(p.getVolume()) };
    },

    mute(args) {
      const p = needPlayer();
      const s = store();
      if (args.muted) p.mute();
      else p.unMute();
      s?.dispatch({ type: "SET_MUTED", payload: Boolean(args.muted) });
      onSchedule(false);
      return { muted: Boolean(p.isMuted?.()) };
    },

    repeat(args) {
      const s = needStore();
      s.dispatch({ type: "SET_REPEAT", payload: args.mode });
      onSchedule(false);
      return { repeat: String(s.getState().queue.repeatMode || "") };
    },

    shuffle() {
      const a = app();
      if (typeof a?.queue?.shuffle !== "function") agentFail("no-queue");
      a.queue.shuffle();
      onSchedule(false);
      return { shuffled: true };
    },

    "ad.skip"() {
      const btn = findAdSkipButton();
      if (!btn) agentFail("not-skippable", "ad cannot be skipped yet");
      pressSkip(btn);
      return { skipped: true };
    },

    play,

    radio(args) {
      if (args.playlistId) {
        return play({
          videoId: args.videoId || "",
          playlistId: args.playlistId,
          params: args.params || "wAEB",
        });
      }
      return play({
        videoId: args.videoId,
        playlistId: `RDAMVM${args.videoId}`,
        params: "wAEB",
      });
    },

    async search(args) {
      const body = args.continuation ? { continuation: args.continuation } : { query: args.q };
      if (args.filter && SEARCH_FILTERS[args.filter]) {
        body.params = decodeURIComponent(SEARCH_FILTERS[args.filter]);
      }
      const data = await innertube("search", body, { timeout: 15_000 });
      return parseSearch(data, { filter: args.filter || "" });
    },

    async suggest(args) {
      const data = await innertube("music/get_search_suggestions", { input: args.q });
      return { suggestions: parseSuggestions(data) };
    },

    async browse(args) {
      const body = args.continuation ? { continuation: args.continuation } : { browseId: args.id };
      if (args.params && !args.continuation) body.params = args.params;
      const data = await innertube("browse", body, { timeout: 15_000 });
      return browse(args.id, data);
    },

    async home() {
      const data = await innertube("browse", { browseId: "FEmusic_home" }, { timeout: 15_000 });
      return browse("FEmusic_home", data);
    },

    async library(args) {
      needSignIn();
      const id = LIBRARY_BROWSE_IDS[args.section];
      if (!id) agentFail("bad-args", "unknown library section");

      const data = await innertube("browse", { browseId: id }, { timeout: 15_000 });
      const out = browse(id, data);

      if (Array.isArray(out.sections)) {
        const seen = new Set();
        for (const sec of out.sections) {
          for (const it of sec.items ?? []) {
            const key = it.videoId || it.browseId || it.playlistId;
            if (key) seen.add(key);
          }
        }
        let token = gridToken(data);
        let pages = 0;
        const deadline = Date.now() + LIBRARY_PAGING_BUDGET_MS;
        while (token && pages < 50) {
          const left = deadline - Date.now();
          if (left < 1000) break;
          pages += 1;
          let more;
          try {
            more = await innertube("browse", { continuation: token }, { timeout: Math.min(15_000, left) });
          } catch {
            break;
          }
          const page = gridPage(more, { thumbPx: 240 });
          const fresh = page.items.filter((it) => {
            const key = it.videoId || it.browseId || it.playlistId;
            if (!key || seen.has(key)) return false;
            seen.add(key);
            return true;
          });
          if (!fresh.length) break;
          if (!out.sections.length) out.sections.push({ title: "", items: [] });
          out.sections[out.sections.length - 1].items.push(...fresh);
          token = page.continuation;
        }
      }
      return out;
    },

    queue: () => queueModel(),
    "queue.add": queueAdd,

    "queue.move"(args) {
      const s = needStore();
      const q = s.getState().queue;
      const n = q.items.length;
      if (args.from < 0 || args.from >= n || args.to < 0 || args.to >= n) {
        agentFail("out-of-range");
      }
      if (args.from === args.to) return { moved: false };
      const currentVid = playingId();
      s.dispatch({ type: "MOVE_ITEM", payload: { fromIndex: args.from, toIndex: args.to } });
      keepSelection(s, currentVid);
      onSchedule(false);
      return { moved: true };
    },

    "queue.remove"(args) {
      const s = needStore();
      const q = s.getState().queue;
      if (args.automix) {
        if (args.index < 0 || args.index >= (q.automixItems?.length ?? 0)) agentFail("out-of-range");
        s.dispatch({ type: "REMOVE_AUTOMIX_ITEM", payload: args.index });
        onSchedule(false);
        return { removed: true };
      }
      if (args.index < 0 || args.index >= q.items.length) agentFail("out-of-range");
      if (args.index === q.selectedItemIndex) agentFail("playing", "cannot remove active song");
      const currentVid = playingId();
      s.dispatch({ type: "REMOVE_ITEM", payload: args.index });
      keepSelection(s, currentVid);
      onSchedule(false);
      return { removed: true };
    },

    async "queue.jump"(args) {
      const s = needStore();
      const a = app();
      const q = s.getState().queue;
      const list = args.automix ? q.automixItems : q.items;
      if (args.index < 0 || args.index >= (list?.length ?? 0)) agentFail("out-of-range");
      const entry = list[args.index];
      if (typeof a?.queue?.selectQueueItem === "function") {
        a.queue.selectQueueItem(entry);
      } else {
        const parsed = panelVideo(entry);
        if (!parsed) agentFail("not-found");
        navigate({
          watchEndpoint: { videoId: parsed.videoId, playlistId: parsed.playlistId || undefined },
        });
      }
      onSchedule(false);
      return { jumped: true };
    },

    "queue.more": queueMore,

    async like(args) {
      needSignIn();
      const ep =
        args.status === "LIKE"
          ? "like/like"
          : args.status === "DISLIKE"
            ? "like/dislike"
            : "like/removelike";
      const scope = accountScopeKey();
      likeRevision += 1;
      likeWrites += 1;
      try {
        await innertube(ep, { target: { videoId: args.videoId } });
      } finally {
        likeWrites -= 1;
      }
      if (stopped || accountScopeKey() !== scope) return { like: args.status };
      if (likeSession !== scope) {
        likeSession = scope;
        likeCache = Object.create(null);
      }
      likeCache[args.videoId] = args.status;
      store()?.dispatch({
        type: "SET_VIDEO_LIKE_STATUS",
        payload: { id: args.videoId, status: args.status },
      });
      onSchedule(false);
      return { like: args.status };
    },

    async lyrics(args) {
      const info = watchInfo(await innertube("next", { videoId: args.videoId, isAudioOnly: true }));
      if (!info.lyricsId) return { kind: "none", lines: [], text: "", source: "" };
      let timed = null;
      try {
        timed = await innertube("browse", { browseId: info.lyricsId }, { mobile: true });
      } catch {
        timed = null;
      }
      const parsedTimed = parseLyrics(timed, null);
      if (parsedTimed.kind === "timed") return parsedTimed;
      const plain = await innertube("browse", { browseId: info.lyricsId });
      return parseLyrics(null, plain);
    },

    async "playlist.create"(args) {
      needSignIn();
      const body = { title: args.title, privacyStatus: "PRIVATE" };
      if (args.videoIds?.length) body.videoIds = args.videoIds;
      const res = await innertube("playlist/create", body);
      if (!res?.playlistId) agentFail("failed", "playlist creation failed");
      return { playlistId: String(res.playlistId) };
    },

    async "playlist.options"(args) {
      needSignIn();
      const res = await innertube("playlist/get_add_to_playlist", {
        videoIds: [args.videoId],
        excludeWatchLater: false,
      });
      return addToPlaylist(res);
    },

    async "playlist.add"(args) {
      needSignIn();
      const res = await innertube("browse/edit_playlist", {
        playlistId: args.playlistId,
        actions: [
          {
            action: "ACTION_ADD_VIDEO",
            addedVideoId: args.videoId,
            dedupeOption: args.force ? "DEDUPE_OPTION_SKIP" : "DEDUPE_OPTION_CHECK",
          },
        ],
      });
      const outcome = playlistEditResult(res);
      if (outcome === "failed") agentFail("failed", "could not add to playlist");
      return outcome === "added" ? { added: true } : { added: false, duplicate: true };
    },

    "eq.set"(args) {
      const built = eq.apply(args, video());
      return { applied: true, built };
    },

    async "account.info"() {
      needSignIn();
      return accountInfo(await innertube("account/account_menu", {}));
    },
  };

  function bumpQueueVersion() {
    queueVersion += 1;
    return queueVersion;
  }

  return {
    app,
    store,
    appState,
    player,
    video,
    continuationOf,
    snapshot,
    accountSnapshot,
    queueModel,
    autoSkipAd,
    syncTrackLike,
    playingId,
    bumpQueueVersion,
    markStopped: () => {
      stopped = true;
    },
    call: async (op, args = {}) => {
      if (location.hostname !== "music.youtube.com") {
        agentFail("engine-not-ready", "not on music.youtube.com");
      }
      if (!Object.prototype.hasOwnProperty.call(ops, op)) {
        agentFail("unknown-op", `unknown page op: ${op}`);
      }
      return ops[op](args);
    },
  };
}
