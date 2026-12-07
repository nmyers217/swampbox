// agent/bootstrap.js — Page lifecycle, rAF hidden-workspace shim, push emitter, and global registration.

import { createEqController } from "./eq.js";
import { ytcfgGet } from "./innertube.js";
import { createPlayerRuntime } from "./player.js";

const AGENT_VERSION = "%%SWAMPBOX_VERSION%%";
const MUSIC_HOST = "music.youtube.com";
const VIDEO_EVENTS = [
  "play",
  "pause",
  "playing",
  "waiting",
  "seeked",
  "durationchange",
  "volumechange",
  "ended",
  "emptied",
  "loadeddata",
  "ratechange",
];

function installHiddenWorkspaceRafShim() {
  if (location.hostname !== MUSIC_HOST || window.__swampboxRafInstalled) return;
  window.__swampboxRafInstalled = true;

  const FRAME_MS = 250;
  const nativeRaf = window.requestAnimationFrame.bind(window);
  const nativeCaf = window.cancelAnimationFrame.bind(window);
  const pending = new Map();
  let nextId = 1;

  window.requestAnimationFrame = (cb) => {
    const id = nextId++;
    const run = (ts) => {
      const entry = pending.get(id);
      if (!entry) return;
      pending.delete(id);
      nativeCaf(entry.raf);
      clearTimeout(entry.timer);
      cb(typeof ts === "number" ? ts : performance.now());
    };
    pending.set(id, { raf: nativeRaf(run), timer: setTimeout(run, FRAME_MS) });
    return id;
  };

  window.cancelAnimationFrame = (id) => {
    const entry = pending.get(id);
    if (!entry) return;
    pending.delete(id);
    nativeCaf(entry.raf);
    clearTimeout(entry.timer);
  };
}

function bootstrapAgent() {
  // Never run inside child iframes (ads, embeds).
  try {
    if (window.top !== window) return;
  } catch {
    return;
  }

  installHiddenWorkspaceRafShim();

  const previous = window.__swampboxAgent;
  if (previous?.version === AGENT_VERSION) return;
  if (typeof previous?.stop === "function") {
    try {
      previous.stop();
    } catch {
      /* ignore old agent cleanup error */
    }
  }

  const emit = (type, data) => {
    try {
      if (typeof window.swampboxPush === "function") {
        window.swampboxPush(JSON.stringify({ type, version: AGENT_VERSION, data }));
      }
    } catch {
      /* daemon not listening */
    }
  };

  let flushTimer = null;
  let seekPending = false;
  let lastPlayerKey = "";
  let lastAccountKey = "";
  let lastItems = null;
  let lastAutomix = null;
  let lastSelected = null;
  let lastMore = null;
  let boundVideo = null;
  let unsubscribe = null;
  let startTimer = null;
  let adTimer = null;

  const eq = createEqController(window);

  const schedule = (isSeek) => {
    if (isSeek) seekPending = true;
    if (flushTimer) return;
    flushTimer = setTimeout(flush, 60);
  };

  const runtime = createPlayerRuntime({
    version: AGENT_VERSION,
    emit,
    eq,
    onSchedule: schedule,
  });

  const onVideoEvent = (ev) => schedule(ev?.type === "seeked");

  function bindVideo() {
    const v = runtime.video();
    if (v === boundVideo) return;
    if (boundVideo) {
      for (const name of VIDEO_EVENTS) boundVideo.removeEventListener(name, onVideoEvent);
    }
    boundVideo = v ?? null;
    if (boundVideo) {
      for (const name of VIDEO_EVENTS) boundVideo.addEventListener(name, onVideoEvent);
      eq.attachVideo(boundVideo);
    }
  }

  function playerKey(s) {
    return [
      s.state,
      s.videoId,
      s.title,
      s.playing,
      s.buffering,
      s.ended,
      s.ad,
      s.adSkippable,
      s.volume,
      s.muted,
      s.repeat,
      s.shuffle,
      s.like,
      s.index,
      s.canNext,
      Math.round(s.duration),
      s.thumb,
      Math.round(s.adDuration),
      s.audioItag,
    ].join("\u0001");
  }

  function flush() {
    flushTimer = null;
    let snap;
    try {
      snap = runtime.snapshot();
    } catch {
      return;
    }

    runtime.syncTrackLike(snap.videoId);
    const key = playerKey(snap);
    if (key !== lastPlayerKey || seekPending) {
      lastPlayerKey = key;
      seekPending = false;
      emit("player", snap);
    }

    const q = runtime.appState()?.queue;
    const more = runtime.continuationOf(runtime.app()) !== "";
    if (
      q &&
      (q.items !== lastItems ||
        q.automixItems !== lastAutomix ||
        q.selectedItemIndex !== lastSelected ||
        more !== lastMore)
    ) {
      lastItems = q.items;
      lastAutomix = q.automixItems;
      lastSelected = q.selectedItemIndex;
      lastMore = more;
      runtime.bumpQueueVersion();
      emit("queue", runtime.queueModel());
    }

    const acc = runtime.accountSnapshot();
    const accKey = `${acc.signedIn}:${acc.premium}:${acc.delegatedSessionId}`;
    if (accKey !== lastAccountKey) {
      lastAccountKey = accKey;
      emit("account", acc);
    }

    bindVideo();
  }

  function stop() {
    runtime.markStopped();
    if (startTimer) clearTimeout(startTimer);
    if (adTimer) clearInterval(adTimer);
    if (flushTimer) clearTimeout(flushTimer);
    startTimer = null;
    adTimer = null;
    flushTimer = null;
    try {
      unsubscribe?.();
    } catch {
      /* ignore */
    }
    unsubscribe = null;
    if (boundVideo) {
      for (const name of VIDEO_EVENTS) boundVideo.removeEventListener(name, onVideoEvent);
      boundVideo = null;
    }
  }

  function waitForApp(tries = 0) {
    if (location.hostname !== MUSIC_HOST) {
      if (location.hostname.includes("consent.youtube.com") || location.hostname.includes("consent.google.com")) {
        emit("consent", { host: location.hostname });
      } else if (location.hostname.includes("accounts.google.com")) {
        emit("signin", { host: location.hostname });
      } else {
        emit("account", runtime.accountSnapshot());
      }
      return;
    }

    const s = runtime.store();
    if (!s || !runtime.player() || !ytcfgGet("INNERTUBE_CONTEXT")) {
      if (tries < 360) {
        startTimer = setTimeout(() => waitForApp(tries + 1), 250);
      } else {
        emit("error", { code: "app-not-found" });
      }
      return;
    }

    unsubscribe = s.subscribe(() => schedule(false));
    bindVideo();
    if (!adTimer) {
      adTimer = setInterval(() => {
        runtime.autoSkipAd();
        runtime.syncTrackLike(runtime.playingId());
      }, 1000);
    }

    lastAccountKey = "";
    emit("hello", { version: AGENT_VERSION, account: runtime.accountSnapshot() });
    flush();
  }

  window.__swampboxAgent = {
    version: AGENT_VERSION,
    sharesEq: true,
    call: runtime.call,
    stop,
  };

  waitForApp(0);
}

if (typeof window !== "undefined" && typeof location !== "undefined") {
  bootstrapAgent();
}
