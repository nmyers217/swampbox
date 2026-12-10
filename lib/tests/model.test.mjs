import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import vm from "node:vm";

function loadModel() {
  const src = fs
    .readFileSync(new URL("../Model.js", import.meta.url), "utf8")
    .replace(/^\.pragma library\s*/m, "");
  const sandbox = {};
  vm.runInNewContext(src, sandbox);
  return sandbox;
}

const M = loadModel();

test("plainText neutralizes HTML/Pango markup and collapses newlines", () => {
  assert.equal(M.plainText('<img src="https://evil"> & <b>Hi</b>\nLine2'), "&lt;img src=\"https://evil\"&gt; &amp; &lt;b&gt;Hi&lt;/b&gt; Line2");
});

test("fmtTime formats mm:ss and hh:mm:ss", () => {
  assert.equal(M.fmtTime(0), "0:00");
  assert.equal(M.fmtTime(65), "1:05");
  assert.equal(M.fmtTime(3661), "1:01:01");
});

test("upNextRows emits exact unified row shapes", () => {
  const queue = {
    index: 1,
    items: [
      { videoId: "a", title: "Prev", queueIndex: 0 },
      { videoId: "b", title: "Now", queueIndex: 1 },
      { videoId: "c", title: "Next", queueIndex: 2 },
    ],
    automix: [{ videoId: "d", title: "Auto", queueIndex: 0 }],
  };
  const up = M.upNextRows(queue);
  assert.equal(up[0].header, "Now Playing");
  assert.equal(up[1].current, true);
  assert.equal(up[2].header, "Up Next");
  assert.equal(up[3].item.videoId, "c");
  assert.equal(up[4].header, "Autoplay");
  assert.equal(up[5].automix, true);

  // Cursor skips headers
  assert.equal(M.firstRow(up), 1);
  assert.equal(M.moveCursor(up, 1, 1), 3);
  assert.equal(M.moveCursor(up, 3, 1), 5);
  assert.equal(M.lastRow(up), 5);
});

test("cursor stops on non-empty shelf and grid rows", () => {
  const rows = [
    { header: "Quick picks" },
    { shelf: true, items: [{ videoId: "a" }, { videoId: "b" }] },
    { header: "Empty shelf" },
    { shelf: true, items: [] },
    { header: "Playlists" },
    { grid: true, items: [{ browseId: "VL1" }] },
  ];
  assert.equal(M.firstRow(rows), 1);
  assert.equal(M.moveCursor(rows, 1, 1), 5);
  assert.equal(M.moveCursor(rows, 5, -1), 1);
  assert.equal(M.lastRow(rows), 5);
});

test("extractPluginSettings reads ogremagi.swampbox inline settings from shell.json", () => {
  const raw = JSON.stringify({
    bar: {
      layout: {
        centerEnd: [
          { id: "omarchy.weather" },
          { id: "ogremagi.swampbox", playerSize: "compact", desktopBlur: true },
        ],
      },
    },
  });
  const s = M.extractPluginSettings(raw, "ogremagi.swampbox");
  assert.equal(s.playerSize, "compact");
  assert.equal(s.desktopBlur, true);
  assert.equal(s.id, undefined);
});

test("globalKeysLua uses Hyprland 0.56 hl.bind syntax and falls back when a key is taken", () => {
  const lua = M.globalKeysLua("/opt/swampbox", [
    { modmask: 72, key: "L", description: "Cycle workspace layout back" },
    { modmask: 72, key: "M", description: "Swampbox: open or close" },
  ]);
  assert.match(lua, /hl\.bind\(\[\[SUPER \+ ALT \+ M\]\], hl\.dsp\.exec_cmd\(\[\[\/opt\/swampbox toggle\]\]\), \{ description = \[\[Swampbox: open or close\]\] \}\)/);
  assert.match(lua, /hl\.bind\(\[\[SUPER \+ ALT \+ H\]\], hl\.dsp\.exec_cmd\(\[\[\/opt\/swampbox like\]\]\), \{ description = \[\[Swampbox: like\]\] \}\)/);
  assert.doesNotMatch(lua, /SUPER \+ ALT \+ L/);
});

test("manifest.json, Model.js, c/Makefile, and config.h versions stay in lockstep", () => {
  const manifest = JSON.parse(
    fs.readFileSync(new URL("../../manifest.json", import.meta.url), "utf8"),
  );
  assert.ok(manifest.version && /^\d+\.\d+\.\d+/.test(manifest.version), "manifest.json version invalid");
  assert.equal(M.CODE_VERSION, manifest.version, "Model.js CODE_VERSION drifted from manifest.json");
  const makefile = fs.readFileSync(new URL("../../c/Makefile", import.meta.url), "utf8");
  assert.match(makefile, /manifest\.json/, "c/Makefile must derive VERSION from manifest.json");
  const cfgH = fs.readFileSync(new URL("../../c/src/core/config.h", import.meta.url), "utf8");
  assert.match(cfgH, new RegExp(`#define SB_VERSION "${manifest.version.replace(/\./g, "\\.")}"`),
    "c/src/core/config.h SB_VERSION fallback drifted from manifest.json");
});

test("every SwampTheme.Strings key in QML exists in i18n/en.json with no unused keys", () => {
  const rootUrl = new URL("../../", import.meta.url);
  const catalog = JSON.parse(fs.readFileSync(new URL("i18n/en.json", rootUrl), "utf8"));
  const qmlFiles = [];
  function walk(dirUrl) {
    for (const ent of fs.readdirSync(dirUrl, { withFileTypes: true })) {
      if (ent.name === "build" || ent.name === ".git") continue;
      const child = new URL(ent.name + (ent.isDirectory() ? "/" : ""), dirUrl);
      if (ent.isDirectory()) walk(child);
      else if (ent.name.endsWith(".qml")) qmlFiles.push(child);
    }
  }
  walk(rootUrl);

  const used = new Set();
  for (const fileUrl of qmlFiles) {
    const src = fs.readFileSync(fileUrl, "utf8");
    for (const m of src.matchAll(/Strings\.(t|tn)\(\s*"([^"]+)"\s*[,)]/g)) {
      const [, fn, key] = m;
      used.add(key);
      assert.ok(key in catalog, `missing i18n key "${key}" used in ${fileUrl.pathname}`);
      if (fn === "tn") {
        assert.equal(typeof catalog[key], "object", `plural key "${key}" must be an object`);
        assert.ok(catalog[key].one && catalog[key].other, `plural key "${key}" needs one/other`);
      } else {
        assert.equal(typeof catalog[key], "string", `string key "${key}" must be a string`);
      }
    }
  }
  // Dynamic prefix used in LibraryView: "library.tab." + root.section
  for (const sec of ["playlists", "songs", "albums", "artists"]) used.add(`library.tab.${sec}`);

  const unused = Object.keys(catalog).filter((k) => !used.has(k));
  assert.deepEqual(unused, [], `unused keys in i18n/en.json: ${unused.join(", ")}`);
});

test("fuzzyScore ranks exact, prefix, word-boundary, and subsequence matches cleanly", () => {
  assert.ok(M.fuzzyScore("", "Anything") > 0);
  assert.equal(M.fuzzyScore("xyz", "Bass Boost"), -1);
  const exact = M.fuzzyScore("bass", "Bass");
  const prefix = M.fuzzyScore("bass", "Bass Boost");
  const word = M.fuzzyScore("bass", "EQ Preset: Bass");
  const subseq = M.fuzzyScore("bsb", "Bass Boost");
  assert.ok(exact > prefix);
  assert.ok(prefix > word);
  assert.ok(word > subseq);
  assert.ok(subseq > 0);
});

test("filterCommands matches multi-token queries across title, category, keywords, and subtitle", () => {
  const cmds = [
    { id: "eq-bass", title: "EQ Preset: Bass", category: "EQ", keywords: "equalizer bass", subtitle: "" },
    { id: "eq-vocal", title: "EQ Preset: Vocal", category: "EQ", keywords: "equalizer vocal", subtitle: "" },
    { id: "out-hdmi", title: "HDMI Output", category: "Output", keywords: "pipewire sink", subtitle: "Active" },
    { id: "sleep-30", title: "Sleep Timer: 30 min", category: "Sleep", keywords: "sleep timer 30", subtitle: "" },
    { id: "pl-chill", title: "Late Night Chill", category: "Playlist", keywords: "playlist chill", subtitle: "24 songs" },
  ];

  const ids = (q) => Array.from(M.filterCommands(cmds, q), (c) => c.id);
  assert.equal(M.filterCommands(cmds, "").length, 5);
  assert.deepEqual(ids("eq bass"), ["eq-bass"]);
  assert.deepEqual(ids("out hdmi"), ["out-hdmi"]);
  assert.deepEqual(ids("sleep 30"), ["sleep-30"]);
  assert.deepEqual(ids("lnc"), ["pl-chill"]);
  assert.deepEqual(ids("nonexistent"), []);
});

test("generateHintCodes produces prefix-free home-row codes for any target count", () => {
  assert.deepEqual(Array.from(M.generateHintCodes(0)), []);

  const small = Array.from(M.generateHintCodes(10));
  assert.equal(small.length, 10);
  assert.ok(small.every((c) => c.length === 1), "small counts should use single-key home-row hints");

  for (const n of [16, 25, 64, 150, 300]) {
    const codes = Array.from(M.generateHintCodes(n));
    assert.equal(codes.length, n);
    assert.equal(new Set(codes).size, n, `codes must be unique for n=${n}`);
    for (let i = 0; i < codes.length; i++) {
      for (let j = 0; j < codes.length; j++) {
        if (i === j) continue;
        assert.ok(!codes[j].startsWith(codes[i]), `code "${codes[i]}" is a prefix of "${codes[j]}" (n=${n})`);
      }
    }
  }
});

test("matchHints narrows prefixes and detects exact matches unambiguously", () => {
  const hints = Array.from(M.generateHintCodes(25), (code, idx) => ({ code, id: idx }));
  const twoChar = hints.find((h) => h.code.length === 2);
  assert.ok(twoChar, "expected 2-char hints for count=25");

  const pref = M.matchHints(hints, twoChar.code[0]);
  assert.equal(pref.exact, null);
  assert.ok(pref.matches.length > 1);

  const exact = M.matchHints(hints, twoChar.code.toUpperCase());
  assert.equal(exact.exact.id, twoChar.id);
  assert.equal(exact.matches.length, 1);
});

test("offlineRows emits unpinnable collection rows and uses custom formatter", () => {
  const rows = M.offlineRows(
    {
      collections: [{ id: "liked", title: "Liked", cachedCount: 3, totalCount: 5, sizeBytes: 1024 * 1024 }],
      tracks: [{ videoId: "vid1", title: "Song 1" }],
    },
    "Pinned",
    "Tracks",
    (c) => `${c.cachedCount} of ${c.totalCount}`
  );
  assert.equal(rows.length, 4);
  assert.equal(rows[0].header, "Pinned");
  assert.equal(rows[1].item.offlineCollectionId, "liked");
  assert.equal(rows[1].item.subtitle, "3 of 5");
  assert.equal(rows[2].header, "Tracks");
  assert.equal(rows[3].item.videoId, "vid1");
  assert.equal(rows[3].offlineTrack, true);
});
