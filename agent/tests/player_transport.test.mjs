import test from "node:test";
import assert from "node:assert/strict";
import { createPlayerRuntime } from "../player.js";

function withFakeDom({ playerEl, appEl, barEl = null }, fn) {
  const prevDocument = globalThis.document;
  const prevLocation = globalThis.location;
  const prevCustomEvent = globalThis.CustomEvent;

  globalThis.location = {
    hostname: "music.youtube.com",
    pathname: "/",
    href: "https://music.youtube.com/",
    assign() {},
  };
  globalThis.CustomEvent = class FakeCustomEvent {
    constructor(type, init = {}) {
      this.type = type;
      this.detail = init.detail;
    }
  };
  globalThis.document = {
    getElementById(id) {
      return id === "movie_player" ? playerEl : null;
    },
    querySelector(sel) {
      if (sel === "ytmusic-app") return appEl;
      if (sel === "ytmusic-player-bar") return barEl;
      if (sel === "video") return playerEl?.querySelector?.("video") ?? null;
      return null;
    },
    querySelectorAll() {
      return [];
    },
  };

  return Promise.resolve()
    .then(fn)
    .finally(() => {
      globalThis.document = prevDocument;
      globalThis.location = prevLocation;
      globalThis.CustomEvent = prevCustomEvent;
    });
}

test("transport play uses fast path when player is already paused with a loaded track", async () => {
  let state = 2;
  let playCalls = 0;
  let eqResumed = 0;
  const playerEl = {
    getPlayerState: () => state,
    getVideoData: () => ({ video_id: "KzJ9y66lPKE" }),
    getCurrentTime: () => 25,
    getDuration: () => 200,
    playVideo() {
      playCalls += 1;
      state = 1;
    },
    pauseVideo() {
      state = 2;
    },
    querySelector: () => ({ paused: state !== 1, ended: false, readyState: 4 }),
  };
  const appEl = {
    queue: { store: { getState: () => ({ queue: { items: [] } }), dispatch() {} } },
  };

  await withFakeDom({ playerEl, appEl }, async () => {
    const rt = createPlayerRuntime({
      version: "test",
      emit() {},
      eq: { resume: () => { eqResumed += 1; } },
      onSchedule() {},
    });
    const res = await rt.call("transport", { action: "play" });
    assert.deepEqual(res, { done: true });
    assert.equal(playCalls, 1);
    assert.equal(eqResumed, 1);
    assert.equal(state, 1);
  });
});

test("transport play on cold wake waits for persistent-queue hydration before calling playVideo", async () => {
  let videoId = "";
  let state = -1;
  let playCalls = 0;
  const playerEl = {
    getPlayerState: () => state,
    getVideoData: () => ({ video_id: videoId }),
    getCurrentTime: () => 0,
    getDuration: () => 200,
    playVideo() {
      playCalls += 1;
      if (videoId) state = 1;
    },
    pauseVideo() {
      state = 2;
    },
    querySelector: () => ({ paused: state !== 1, ended: false, readyState: videoId ? 4 : 0 }),
  };
  const appEl = {
    queue: { store: { getState: () => ({ queue: { items: [] } }), dispatch() {} } },
  };

  // Simulate YouTube Music restoring its persistent queue ~250ms after agent hello.
  setTimeout(() => {
    videoId = "KzJ9y66lPKE";
    state = 5;
  }, 250);

  await withFakeDom({ playerEl, appEl }, async () => {
    const rt = createPlayerRuntime({
      version: "test",
      emit() {},
      eq: { resume() {} },
      onSchedule() {},
    });
    await rt.call("transport", { action: "play", coldWake: true });
    assert.equal(state, 1);
    assert.equal(playCalls, 1);
  });
});

test("transport play retries via player-bar button if first cold playVideo is ignored", async () => {
  let state = 5;
  let playCalls = 0;
  let barClicks = 0;
  const playerEl = {
    getPlayerState: () => state,
    getVideoData: () => ({ video_id: "KzJ9y66lPKE" }),
    getCurrentTime: () => 0,
    getDuration: () => 200,
    playVideo() {
      playCalls += 1;
      // Ignore first cold playVideo() call to mimic YT Music boot re-cue.
    },
    pauseVideo() {
      state = 2;
    },
    querySelector: () => ({ paused: state !== 1, ended: false, readyState: 0 }),
  };
  const barEl = {
    querySelector(sel) {
      if (sel === "#play-pause-button button") {
        return {
          getAttribute: () => "Play",
          click() {
            barClicks += 1;
            state = 1;
          },
        };
      }
      return null;
    },
  };
  const appEl = {
    queue: { store: { getState: () => ({ queue: { items: [] } }), dispatch() {} } },
  };

  await withFakeDom({ playerEl, appEl, barEl }, async () => {
    const rt = createPlayerRuntime({
      version: "test",
      emit() {},
      eq: { resume() {} },
      onSchedule() {},
    });
    await rt.call("transport", { action: "play", coldWake: true });
    assert.equal(playCalls, 1);
    assert.equal(barClicks, 1);
    assert.equal(state, 1);
  });
});

test("transport play falls back to daemon resume hint and seeks to saved position when queue stays empty", async () => {
  let videoId = "";
  let state = -1;
  let currentTime = 0;
  let navigatedEndpoint = null;
  const playerEl = {
    getPlayerState: () => state,
    getVideoData: () => ({ video_id: videoId }),
    getCurrentTime: () => currentTime,
    getDuration: () => 200,
    playVideo() {
      if (videoId) state = 1;
    },
    pauseVideo() {
      state = 2;
    },
    seekTo(t) {
      currentTime = t;
    },
    querySelector: () => ({ paused: state !== 1, ended: false, readyState: videoId ? 4 : 0 }),
  };
  const appEl = {
    queue: { store: { getState: () => ({ queue: { items: [] } }), dispatch() {} } },
    dispatchEvent(ev) {
      if (ev.type === "yt-navigate") {
        navigatedEndpoint = ev.detail.endpoint;
        videoId = ev.detail.endpoint.watchEndpoint.videoId;
        state = 1;
      }
    },
  };

  await withFakeDom({ playerEl, appEl }, async () => {
    const rt = createPlayerRuntime({
      version: "test",
      emit() {},
      eq: { resume() {} },
      onSchedule() {},
    });
    await rt.call("transport", {
      action: "play",
      coldWake: true,
      resume: { videoId: "KzJ9y66lPKE", playlistId: "LM", position: 42.5 },
    });
    assert.equal(navigatedEndpoint?.watchEndpoint?.videoId, "KzJ9y66lPKE");
    assert.equal(navigatedEndpoint?.watchEndpoint?.playlistId, "LM");
    assert.equal(state, 1);
    assert.equal(currentTime, 42.5);
  });
});
