.pragma library

var PLUGIN_ID = "ogremagi.swampbox"
var CODE_VERSION = "3.3.0"

var EQ_BAND_HZ = [32, 64, 125, 250, 500, 1000, 2000, 4000, 8000, 16000]
var EQ_BAND_LABELS = ["32", "64", "125", "250", "500", "1k", "2k", "4k", "8k", "16k"]

var EQ_PRESETS = {
  flat:     { label: "Flat",     bands: [0, 0, 0, 0, 0, 0, 0, 0, 0, 0], preamp: 0 },
  bass:     { label: "Bass",     bands: [6, 5, 3, 1, 0, 0, 0, 1, 2, 2], preamp: -2 },
  treble:   { label: "Treble",   bands: [0, 0, 0, 0, 1, 2, 3, 4, 5, 5], preamp: -1 },
  vocal:    { label: "Vocal",    bands: [-2, -1, 0, 2, 4, 4, 3, 1, 0, -1], preamp: -1 },
  loudness: { label: "Loudness", bands: [5, 4, 1, 0, -1, 0, 1, 2, 4, 5], preamp: -2 }
}

var SLEEP_OPTIONS = [
  { label: "Off", minutes: 0 },
  { label: "15 min", minutes: 15 },
  { label: "30 min", minutes: 30 },
  { label: "45 min", minutes: 45 },
  { label: "60 min", minutes: 60 },
  { label: "End of track", minutes: -1 }
]

var QUALITY_BY_ITAG = {
  "774": "Opus 256k",
  "251": "Opus 128k",
  "250": "Opus 70k",
  "249": "Opus 50k",
  "141": "AAC 256k",
  "140": "AAC 128k",
  "139": "AAC 48k"
}

function clamp(v, lo, hi) {
  return Math.max(lo, Math.min(hi, v))
}

function plainText(raw) {
  return String(raw === undefined || raw === null ? "" : raw)
    .replace(/[\r\n\t]+/g, " ")
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .trim()
}

function fmtTime(sec) {
  var total = Math.max(0, Math.floor(Number(sec) || 0))
  var h = Math.floor(total / 3600)
  var m = Math.floor((total % 3600) / 60)
  var s = total % 60
  return (h > 0 ? h + ":" + (m < 10 ? "0" : "") : "") + m + ":" + (s < 10 ? "0" : "") + s
}

function formatBytes(bytes) {
  var b = Math.max(0, Number(bytes) || 0)
  if (b < 1024) return Math.round(b) + " B"
  if (b < 1024 * 1024) return (b / 1024).toFixed(1) + " KB"
  if (b < 1024 * 1024 * 1024) return (b / (1024 * 1024)).toFixed(1) + " MB"
  return (b / (1024 * 1024 * 1024)).toFixed(2) + " GB"
}

function positionAt(player, nowMs) {
  if (!player || !player.videoId) return 0
  var pos = Number(player.position) || 0
  var at = Number(player.at || player.timestampMs) || 0
  if (player.playing && !player.buffering && !player.ad && at > 0) {
    pos += Math.max(0, (nowMs - at) / 1000)
  }
  var dur = Number(player.duration) || 0
  return dur > 0 ? clamp(pos, 0, dur) : Math.max(0, pos)
}

function artistsText(list) {
  var out = []
  var arr = list || []
  for (var i = 0; i < arr.length; i++) {
    if (arr[i] && arr[i].name) out.push(arr[i].name)
  }
  return out.join(", ")
}

function rowSubtitle(item) {
  if (!item) return ""
  if (item.videoId) return artistsText(item.artists) || (item.album ? item.album.name : "")
  return item.subtitle || artistsText(item.artists)
}

function labelled(label, subtitle) {
  return label ? (subtitle ? label + " · " + subtitle : label) : (subtitle || "")
}

function qualityLabel(itag) {
  var key = String(itag || "")
  return QUALITY_BY_ITAG[key] || ""
}

function nextRepeat(mode) {
  return mode === "NONE" ? "ALL" : mode === "ALL" ? "ONE" : "NONE"
}

function repeatLabel(mode) {
  return mode === "ALL" ? "Repeat all" : mode === "ONE" ? "Repeat one" : "Repeat off"
}

function nextLike(status) {
  return status === "LIKE" ? "INDIFFERENT" : "LIKE"
}

function volumeAfter(current, steps) {
  return clamp(Math.round((Number(current) || 0) + steps * 5), 0, 100)
}

function parseEqBands(raw) {
  var arr = []
  if (Array.isArray(raw)) {
    arr = raw
  } else if (typeof raw === "string") {
    try { arr = JSON.parse(raw) } catch (e) { arr = [] }
  }
  var out = []
  for (var i = 0; i < 10; i++) {
    out.push(clamp(Number(arr[i]) || 0, -12, 12))
  }
  return out
}

// ------------------------------------------------------------------ Unified Row List Contract
// Every list view uses the exact same row object shapes:
//   Header: { header: string, more?: string, moreParams?: string, upNext?: bool }
//   Shelf:  { shelf: true, items: [...] }
//   Grid:   { grid: true, items: [...] }
//   Item:   { item: {...}, label?: string, n?: number, queueIndex?: number, current?: bool, automix?: bool }

var KIND_LABELS = { song: "Song", video: "Video", episode: "Episode" }

var SEARCH_GROUPS = [
  { key: "top", label: "Top result", most: 1 },
  { key: "songs", label: "Songs", most: 6 },
  { key: "albums", label: "Albums", most: 4 },
  { key: "artists", label: "Artists", most: 3 },
  { key: "playlists", label: "Playlists", most: 4 },
  { key: "videos", label: "Videos", most: 3 }
]

function searchRows(result, filter) {
  var rows = []
  if (!result) return rows
  if (!filter && Array.isArray(result.all)) {
    if (result.top) {
      rows.push({ header: "Top result" })
      rows.push({ item: result.top, label: KIND_LABELS[result.top.kind] || "" })
    }
    if (result.all.length) {
      rows.push({ header: result.top ? "More results" : "Results" })
      for (var i = 0; i < result.all.length; i++) {
        var it = result.all[i]
        rows.push({ item: it, label: KIND_LABELS[it.kind] || "" })
      }
    }
    return rows
  }
  for (var g = 0; g < SEARCH_GROUPS.length; g++) {
    var group = SEARCH_GROUPS[g]
    if (filter && group.key !== filter) continue
    var list = group.key === "top" ? (result.top ? [result.top] : []) : (result[group.key] || [])
    if (!filter) list = list.slice(0, group.most)
    if (!list.length) continue
    if (!filter) {
      rows.push({
        header: group.label,
        more: group.key !== "top" && (result[group.key] || []).length > group.most ? group.key : ""
      })
    }
    for (var j = 0; j < list.length; j++) rows.push({ item: list[j] })
  }
  return rows
}

function sectionRows(sections, mostPerSection) {
  var rows = []
  var secs = sections || []
  for (var s = 0; s < secs.length; s++) {
    var sec = secs[s]
    if (!sec || !sec.items || !sec.items.length) continue
    if (sec.title) {
      rows.push({
        header: sec.title,
        more: sec.more ? sec.more.browseId : "",
        moreParams: sec.more ? sec.more.params : ""
      })
    }
    var list = mostPerSection ? sec.items.slice(0, mostPerSection) : sec.items
    for (var i = 0; i < list.length; i++) rows.push({ item: list[i] })
  }
  return rows
}

function mostlySongs(items) {
  if (!items || !items.length) return false
  var count = 0
  for (var i = 0; i < items.length; i++) {
    if (items[i] && items[i].videoId) count++
  }
  return count >= items.length * 0.8
}

function shelfRows(sections, mostSongs) {
  var rows = []
  var secs = sections || []
  for (var s = 0; s < secs.length; s++) {
    var sec = secs[s]
    if (!sec || !sec.items || !sec.items.length) continue
    if (sec.title) {
      rows.push({
        header: sec.title,
        more: sec.more ? sec.more.browseId : "",
        moreParams: sec.more ? sec.more.params : ""
      })
    }
    if (mostlySongs(sec.items)) {
      var list = mostSongs ? sec.items.slice(0, mostSongs) : sec.items
      for (var i = 0; i < list.length; i++) rows.push({ item: list[i] })
    } else {
      rows.push({ shelf: true, items: sec.items.slice(0, 24) })
    }
  }
  return rows
}

function gridRows(sections) {
  var rows = []
  var secs = sections || []
  var nonEmpty = 0
  for (var k = 0; k < secs.length; k++) {
    if (secs[k] && secs[k].items && secs[k].items.length) nonEmpty++
  }
  for (var s = 0; s < secs.length; s++) {
    var sec = secs[s]
    if (!sec || !sec.items || !sec.items.length) continue
    if (nonEmpty > 1 && sec.title) rows.push({ header: sec.title })
    rows.push({ grid: true, items: sec.items })
  }
  return rows
}

function trackRows(tracks) {
  var rows = []
  var list = tracks || []
  for (var i = 0; i < list.length; i++) rows.push({ item: list[i], n: i + 1 })
  return rows
}

function upNextRows(queue) {
  var rows = []
  if (!queue) return rows
  var items = queue.items || []
  var ci = -1
  for (var i = 0; i < items.length; i++) {
    var qi = typeof items[i].queueIndex === "number" ? items[i].queueIndex : i
    if (qi === queue.index) { ci = i; break }
  }
  if (ci >= 0) {
    rows.push({ header: "Now Playing" })
    rows.push({
      item: items[ci],
      queueIndex: typeof items[ci].queueIndex === "number" ? items[ci].queueIndex : ci,
      current: true
    })
  }
  var next = items.slice(ci + 1)
  if (next.length) {
    rows.push({ header: "Up Next", upNext: true })
    for (var j = 0; j < next.length; j++) {
      var k = ci + 1 + j
      rows.push({
        item: next[j],
        queueIndex: typeof next[j].queueIndex === "number" ? next[j].queueIndex : k,
        current: false
      })
    }
  }
  var auto = queue.automix || []
  if (auto.length) {
    rows.push({ header: "Autoplay" })
    for (var a = 0; a < auto.length; a++) {
      rows.push({
        item: auto[a],
        queueIndex: typeof auto[a].queueIndex === "number" ? auto[a].queueIndex : a,
        automix: true
      })
    }
  }
  return rows
}

function queueRows(queue) {
  var rows = []
  if (!queue) return rows
  var items = queue.items || []
  for (var i = 0; i < items.length; i++) {
    var qi = typeof items[i].queueIndex === "number" ? items[i].queueIndex : i
    rows.push({ item: items[i], queueIndex: qi, current: qi === queue.index })
  }
  var auto = queue.automix || []
  if (auto.length) {
    rows.push({ header: "Autoplay" })
    for (var j = 0; j < auto.length; j++) {
      rows.push({
        item: auto[j],
        queueIndex: typeof auto[j].queueIndex === "number" ? auto[j].queueIndex : j,
        automix: true
      })
    }
  }
  return rows
}

function isStop(row) {
  if (!row || row.header) return false
  if (row.shelf || row.grid) return Array.isArray(row.items) && row.items.length > 0
  return !!row.item
}

function lastRow(rows) {
  var arr = rows || []
  for (var i = arr.length - 1; i >= 0; i--) {
    if (isStop(arr[i])) return i
  }
  return -1
}

function firstRow(rows) {
  var arr = rows || []
  for (var i = 0; i < arr.length; i++) {
    if (isStop(arr[i])) return i
  }
  return -1
}

function moveCursor(rows, index, delta) {
  if (!rows || !rows.length) return -1
  var i = index
  if (i < 0) i = delta > 0 ? -1 : rows.length
  for (var step = 0; step < rows.length; step++) {
    i += delta > 0 ? 1 : -1
    if (i < 0 || i >= rows.length) {
      return index >= 0 && index < rows.length && isStop(rows[index]) ? index : firstRow(rows)
    }
    if (isStop(rows[i])) return i
  }
  return index
}

function lyricIndex(lines, ms) {
  var arr = lines || []
  var lo = 0, hi = arr.length - 1, ans = -1
  while (lo <= hi) {
    var mid = (lo + hi) >> 1
    if (arr[mid].t <= ms) { ans = mid; lo = mid + 1 } else hi = mid - 1
  }
  return ans
}

function extractPluginSettings(shellJsonText, pluginId) {
  try {
    var parsed = JSON.parse(String(shellJsonText || "{}"))
    var layout = parsed && parsed.bar && parsed.bar.layout ? parsed.bar.layout : {}
    var sections = ["left", "centerBegin", "center", "centerEnd", "right", "tray"]
    for (var s = 0; s < sections.length; s++) {
      var list = layout[sections[s]] || []
      for (var i = 0; i < list.length; i++) {
        if (list[i] && list[i].id === pluginId) {
          var copy = {}
          for (var k in list[i]) {
            if (k !== "id") copy[k] = list[i][k]
          }
          return copy
        }
      }
    }
  } catch (e) { /* ignore invalid JSON */ }
  return {}
}

function engineLine(engine, account) {
  var st = engine ? engine.status : "stopped"
  if (st === "ready") return ""
  if (st === "starting") return "Starting YouTube Music…"
  if (st === "signin") return "Sign in via the Google window"
  if (st === "error") return (engine && engine.error) || "Engine error"
  return "Swampbox is off"
}

function errorText(code) {
  switch (code) {
    case "not-signed-in": return "Sign in to YouTube Music to do that"
    case "bad-args": return "Invalid request"
    case "timeout": return "YouTube Music took too long to respond"
    case "engine-stopped": return "Swampbox engine is off"
    case "engine-not-ready": return "YouTube Music is still starting"
    case "playing": return "Cannot remove the currently playing song"
    case "not-found": return "Nothing found"
    default: return code ? String(code) : "Request failed"
  }
}

function globalKeysLua(binPath, existingBinds) {
  var taken = {}
  var list = Array.isArray(existingBinds) ? existingBinds : []
  for (var i = 0; i < list.length; i++) {
    var b = list[i]
    if (!b) continue
    // Ignore our own Swampbox binds so re-syncing cleanly replaces them.
    if (String(b.description || "").indexOf("Swampbox:") === 0) continue
    var key = String(b.modmask || 0) + ":" + String(b.key || "").toUpperCase()
    taken[key] = true
  }
  // SUPER (64) + ALT (8) = 72. Each action has ordered fallback keys so we never
  // overwrite an existing Omarchy or user shortcut (e.g. SUPER+ALT+L is layout).
  var bindings = [
    { keys: ["M", "Y"], cmd: "toggle", desc: "Swampbox: open or close" },
    { keys: ["P", "SPACE"], cmd: "play-pause", desc: "Swampbox: play or pause" },
    { keys: ["N", "RIGHT"], cmd: "next", desc: "Swampbox: next song" },
    { keys: ["B", "LEFT"], cmd: "prev", desc: "Swampbox: previous song" },
    { keys: ["L", "H"], cmd: "like", desc: "Swampbox: like" }
  ]
  var lines = [
    "local B = _G.__swampbox_keys; if B then for _, k in ipairs(B) do pcall(hl.unbind, k) end end; _G.__swampbox_keys = {}"
  ]
  for (var j = 0; j < bindings.length; j++) {
    var spec = bindings[j]
    var chosen = ""
    for (var c = 0; c < spec.keys.length; c++) {
      var cand = spec.keys[c]
      if (!taken["72:" + cand]) {
        chosen = cand
        taken["72:" + cand] = true
        break
      }
    }
    if (!chosen) continue
    var combo = "SUPER + ALT + " + chosen
    lines.push(
      "hl.bind([[" + combo + "]], hl.dsp.exec_cmd([[" + binPath + " " + spec.cmd + "]]), { description = [[" + spec.desc + "]] })"
    )
    lines.push("table.insert(_G.__swampbox_keys, [[" + combo + "]])")
  }
  return lines.join("; ")
}

var KEYS_OFF_LUA =
  "local B = _G.__swampbox_keys; if B then for _, k in ipairs(B) do pcall(hl.unbind, k) end end; _G.__swampbox_keys = nil"

// ------------------------------------------------------------------ Command Palette Fuzzy Search
function fuzzyScore(query, text) {
  var q = String(query || "").trim().toLowerCase()
  if (!q) return 1
  var t = String(text || "").toLowerCase()
  if (!t) return -1
  if (t === q) return 1000
  var idx = t.indexOf(q)
  if (idx === 0) return 800 - Math.min(200, t.length - q.length)
  if (idx > 0) {
    var prevCh = t.charAt(idx - 1)
    var atBoundary = prevCh === " " || prevCh === "-" || prevCh === "/" || prevCh === ":" || prevCh === "(" || prevCh === "+" || prevCh === "_"
    return (atBoundary ? 650 : 500) - Math.min(200, idx * 2 + (t.length - q.length))
  }
  var qi = 0
  var score = 0
  var consecutive = 0
  var firstMatch = -1
  for (var ti = 0; ti < t.length && qi < q.length; ti++) {
    if (t.charAt(ti) === q.charAt(qi)) {
      if (firstMatch < 0) firstMatch = ti
      consecutive++
      score += 12 + consecutive * 6
      if (ti === 0) {
        score += 24
      } else {
        var before = t.charAt(ti - 1)
        if (before === " " || before === "-" || before === "/" || before === ":" || before === "(" || before === "+" || before === "_") {
          score += 18
        }
      }
      qi++
    } else {
      consecutive = 0
    }
  }
  if (qi < q.length) return -1
  return Math.max(1, score - firstMatch - Math.floor((t.length - q.length) / 2))
}

function filterCommands(commands, rawQuery) {
  var list = Array.isArray(commands) ? commands : []
  var q = String(rawQuery || "").trim().toLowerCase()
  if (!q) return list.slice()
  var tokens = q.split(/\s+/).filter(function(tok) { return tok.length > 0 })
  var scored = []
  for (var i = 0; i < list.length; i++) {
    var cmd = list[i]
    if (!cmd) continue
    var title = String(cmd.title || "")
    var category = String(cmd.category || "")
    var subtitle = String(cmd.subtitle || "")
    var keywords = String(cmd.keywords || "")
    var combined = title + " " + category + " " + keywords + " " + subtitle
    var total = 0
    var ok = true
    for (var k = 0; k < tokens.length; k++) {
      var tok = tokens[k]
      var sTitle = fuzzyScore(tok, title)
      var sCat = fuzzyScore(tok, category)
      var sKey = fuzzyScore(tok, keywords)
      var sSub = fuzzyScore(tok, subtitle)
      var sAll = fuzzyScore(tok, combined)
      var best = Math.max(
        sTitle > 0 ? sTitle * 3 : -1,
        sKey > 0 ? Math.floor(sKey * 2) : -1,
        sCat > 0 ? Math.floor(sCat * 1.6) : -1,
        sSub > 0 ? Math.floor(sSub * 1.3) : -1,
        sAll
      )
      if (best < 0) { ok = false; break }
      total += best
    }
    if (ok) {
      // Bonus if full query matches title directly
      var fullTitle = fuzzyScore(q, title)
      if (fullTitle > 0) total += fullTitle * 2
      scored.push({ cmd: cmd, score: total, order: i })
    }
  }
  scored.sort(function(a, b) {
    if (b.score !== a.score) return b.score - a.score
    return a.order - b.order
  })
  var out = []
  for (var j = 0; j < scored.length; j++) out.push(scored[j].cmd)
  return out
}

// ------------------------------------------------------------------ Hint Mode (Prefix-Free Codes)
var HINT_CHARS_HOME = "asdfjklghqweruio"
var HINT_CHARS_FULL = "asdfjklghqweruioptyzxcvbnm"

function generateHintCodes(count) {
  var n = Math.max(0, Math.floor(Number(count) || 0))
  if (n === 0) return []
  var chars = n <= HINT_CHARS_HOME.length * HINT_CHARS_HOME.length ? HINT_CHARS_HOME : HINT_CHARS_FULL
  var a = chars.length
  var p = 0
  while ((a - p) + p * a < n && p < a) p++
  var singles = a - p
  var codes = []
  for (var i = 0; i < singles && codes.length < n; i++) {
    codes.push(chars.charAt(i))
  }
  for (var pi = singles; pi < a && codes.length < n; pi++) {
    var pref = chars.charAt(pi)
    for (var j = 0; j < a && codes.length < n; j++) {
      codes.push(pref + chars.charAt(j))
    }
  }
  return codes
}

function matchHints(hints, rawTyped) {
  var list = Array.isArray(hints) ? hints : []
  var typed = String(rawTyped || "").trim().toLowerCase()
  if (!typed) return { exact: null, matches: list.slice() }
  var matches = []
  var exact = null
  for (var i = 0; i < list.length; i++) {
    var h = list[i]
    if (!h || !h.code) continue
    var code = String(h.code).toLowerCase()
    if (code === typed) {
      exact = h
      matches.push(h)
    } else if (code.indexOf(typed) === 0) {
      matches.push(h)
    }
  }
  return { exact: exact, matches: matches }
}
