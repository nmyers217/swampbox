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

test("upNextRows and queueRows emit exact unified row shapes", () => {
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
