// agent/eq.js — Shared document-scoped WebAudio 10-band EQ + DynamicsCompressor.
// Lives on `window.__swampboxEq` with a WeakMap of wrapped <video> elements so
// agent upgrades and <video> swaps never throw or silence audio.

export const EQ_FILTERS = [
  { type: "lowshelf", freq: 32 },
  { type: "peaking", freq: 64, q: 1.0 },
  { type: "peaking", freq: 125, q: 1.0 },
  { type: "peaking", freq: 250, q: 1.0 },
  { type: "peaking", freq: 500, q: 1.0 },
  { type: "peaking", freq: 1000, q: 1.0 },
  { type: "peaking", freq: 2000, q: 1.0 },
  { type: "peaking", freq: 4000, q: 1.0 },
  { type: "peaking", freq: 8000, q: 1.0 },
  { type: "highshelf", freq: 16000 },
];

export function dbToGain(db) {
  return 10 ** ((Number(db) || 0) / 20);
}

export function isFlatEq(settings) {
  if (!settings) return true;
  if (settings.loudness) return false;
  if ((Number(settings.preamp) || 0) !== 0) return false;
  const bands = settings.bands ?? [];
  return bands.every((b) => (Number(b) || 0) === 0);
}

export function createEqController(win = typeof window !== "undefined" ? window : {}) {
  let graph = win.__swampboxEq?.ctx ? win.__swampboxEq : null;
  let activeEl = null;
  let lastSettings = null;

  function wireOutput(loudness) {
    if (!graph) return;
    try {
      graph.tail.disconnect();
    } catch {
      /* ignore unconnected */
    }
    try {
      graph.compressor.disconnect();
    } catch {
      /* ignore unconnected */
    }
    if (loudness) {
      graph.tail.connect(graph.compressor);
      graph.compressor.connect(graph.ctx.destination);
    } else {
      graph.tail.connect(graph.ctx.destination);
    }
  }

  function buildGraph() {
    const AudioCtx = win.AudioContext || win.webkitAudioContext;
    if (!AudioCtx) return null;
    const ctx = new AudioCtx();
    const preamp = ctx.createGain();
    const biquads = EQ_FILTERS.map((spec) => {
      const node = ctx.createBiquadFilter();
      node.type = spec.type;
      node.frequency.value = spec.freq;
      if (spec.q) node.Q.value = spec.q;
      return node;
    });
    const compressor = ctx.createDynamicsCompressor();
    let tail = preamp;
    for (const b of biquads) {
      tail.connect(b);
      tail = b;
    }
    const built = { ctx, preamp, biquads, compressor, tail, sources: new WeakMap() };
    win.__swampboxEq = built;
    return built;
  }

  function ensureElement(el) {
    if (!el) return false;
    if (activeEl === el && graph) return true;
    try {
      if (!graph) {
        graph = buildGraph();
        if (!graph) return false;
        wireOutput(Boolean(lastSettings?.loudness));
      }
      if (!graph.sources.has(el)) {
        const source = graph.ctx.createMediaElementSource(el);
        source.connect(graph.preamp);
        graph.sources.set(el, source);
      }
      activeEl = el;
      return true;
    } catch {
      return false;
    }
  }

  function apply(rawSettings, el) {
    const enabled = rawSettings?.enabled !== false;
    const normalized = enabled
      ? {
          bands: Array.isArray(rawSettings?.bands) ? rawSettings.bands : [],
          preamp: Number(rawSettings?.preamp) || 0,
          loudness: Boolean(rawSettings?.loudness),
        }
      : { bands: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0], preamp: 0, loudness: false };

    lastSettings = normalized;
    if (!graph && isFlatEq(normalized)) return false;
    if (!ensureElement(el)) return false;

    graph.preamp.gain.value = dbToGain(normalized.preamp);
    graph.biquads.forEach((node, idx) => {
      node.gain.value = Number(normalized.bands[idx]) || 0;
    });
    wireOutput(normalized.loudness);
    resume();
    return true;
  }

  function resume() {
    if (graph?.ctx?.state === "suspended" && typeof graph.ctx.resume === "function") {
      graph.ctx.resume().catch(() => {});
    }
  }

  function attachVideo(el) {
    if (!el) return;
    if (lastSettings) apply({ enabled: true, ...lastSettings }, el);
    else if (graph) ensureElement(el);
  }

  return { apply, attachVideo, resume, hasGraph: () => Boolean(graph) };
}
