import test from "node:test";
import assert from "node:assert/strict";
import { buildInnertubeHeaders } from "../innertube.js";
import { createEqController, dbToGain, isFlatEq } from "../eq.js";

test("buildInnertubeHeaders attaches SAPISIDHASH and Brand Account X-Goog-PageId", async () => {
  const cfg = {
    LOGGED_IN: true,
    SESSION_INDEX: 0,
    DELEGATED_SESSION_ID: "110022334455667788990",
    INNERTUBE_CONTEXT_CLIENT_NAME: 67,
    INNERTUBE_CLIENT_VERSION: "1.20261205.01.00",
    VISITOR_DATA: "Cgt2aXNpdG9y",
  };
  const headers = await buildInnertubeHeaders({
    origin: "https://music.youtube.com",
    cookieStr: "FOO=1; SAPISID=secret_sapisid_value; BAR=2",
    getCfg: (k) => cfg[k],
    nowSec: 1_700_000_000,
  });

  assert.match(headers.Authorization, /^SAPISIDHASH 1700000000_[0-9a-f]{40}$/);
  assert.equal(headers["X-Goog-AuthUser"], "0");
  assert.equal(headers["X-Goog-PageId"], "110022334455667788990");
  assert.equal(headers["X-Goog-Visitor-Id"], "Cgt2aXNpdG9y");
});

test("EQ stays lazy on flat config and reuses shared MediaElementSource across video swaps", () => {
  assert.equal(isFlatEq({ bands: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0], preamp: 0, loudness: false }), true);
  assert.equal(isFlatEq({ bands: [3, 0, 0, 0, 0, 0, 0, 0, 0, 0], preamp: 0, loudness: false }), false);
  assert.ok(Math.abs(dbToGain(6) - 1.99526) < 0.01);

  let wrappedCount = 0;
  class FakeAudioContext {
    destination = { id: "dest" };
    createGain() {
      return { gain: { value: 1 }, connect() {}, disconnect() {} };
    }
    createBiquadFilter() {
      return { type: "", frequency: { value: 0 }, Q: { value: 0 }, gain: { value: 0 }, connect() {}, disconnect() {} };
    }
    createDynamicsCompressor() {
      return { connect() {}, disconnect() {} };
    }
    createMediaElementSource() {
      wrappedCount += 1;
      return { connect() {} };
    }
  }

  const fakeWin = { AudioContext: FakeAudioContext };
  const eq = createEqController(fakeWin);
  const videoA = { id: "videoA" };
  const videoB = { id: "videoB" };

  // Flat EQ does not construct WebAudio graph at all.
  assert.equal(eq.apply({ enabled: false, bands: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0], preamp: 0, loudness: false }, videoA), false);
  assert.equal(eq.hasGraph(), false);

  // Non-flat EQ builds graph and wraps videoA once.
  assert.equal(eq.apply({ enabled: true, bands: [4, 2, 0, 0, 0, 0, 0, 0, 0, 0], preamp: -1, loudness: true }, videoA), true);
  assert.equal(eq.hasGraph(), true);
  assert.equal(wrappedCount, 1);

  // Swapping to videoB wraps videoB; swapping back to videoA reuses WeakMap entry!
  eq.attachVideo(videoB);
  assert.equal(wrappedCount, 2);
  eq.attachVideo(videoA);
  assert.equal(wrappedCount, 2);
});
