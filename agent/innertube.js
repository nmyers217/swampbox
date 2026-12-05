// agent/innertube.js — Modern ES2022+ InnerTube API client with native Brand Account (X-Goog-PageId) support.

export function ytcfgGet(key) {
  try {
    return typeof window !== "undefined" &&
      window.ytcfg &&
      typeof window.ytcfg.get === "function"
      ? window.ytcfg.get(key)
      : undefined;
  } catch {
    return undefined;
  }
}

export function isSignedIn() {
  return ytcfgGet("LOGGED_IN") === true;
}

export function isPremium() {
  return isSignedIn() && ytcfgGet("IS_SUBSCRIBER") === true;
}

export function delegatedSessionId() {
  return String(ytcfgGet("DELEGATED_SESSION_ID") ?? "");
}

export function accountScopeKey() {
  if (!isSignedIn()) return "";
  return `${ytcfgGet("SESSION_INDEX") ?? 0}:${delegatedSessionId()}`;
}

export function readCookie(name, cookieStr = typeof document !== "undefined" ? document.cookie : "") {
  if (!cookieStr) return "";
  for (const part of cookieStr.split("; ")) {
    const eq = part.indexOf("=");
    if (eq > 0 && part.slice(0, eq) === name) {
      return decodeURIComponent(part.slice(eq + 1));
    }
  }
  return "";
}

async function sha1Hex(input) {
  const data = new TextEncoder().encode(input);
  const hash = await crypto.subtle.digest("SHA-1", data);
  return Array.from(new Uint8Array(hash), (b) => b.toString(16).padStart(2, "0")).join("");
}

export function agentFail(code, message = code) {
  const err = new Error(message);
  err.code = code;
  throw err;
}

/**
 * Build request headers for InnerTube, including SAPISIDHASH and X-Goog-PageId for Brand Accounts.
 */
export async function buildInnertubeHeaders({
  mobile = false,
  origin = typeof location !== "undefined" ? location.origin : "https://music.youtube.com",
  cookieStr = typeof document !== "undefined" ? document.cookie : "",
  getCfg = ytcfgGet,
  nowSec = Math.floor(Date.now() / 1000),
} = {}) {
  const headers = { "Content-Type": "application/json" };
  if (mobile) return headers;

  headers["X-Youtube-Client-Name"] = String(getCfg("INNERTUBE_CONTEXT_CLIENT_NAME") ?? 67);
  headers["X-Youtube-Client-Version"] = String(getCfg("INNERTUBE_CLIENT_VERSION") ?? "");
  headers["X-Origin"] = origin;

  const visitor = getCfg("VISITOR_DATA");
  if (visitor) headers["X-Goog-Visitor-Id"] = String(visitor);

  const sapisid = readCookie("SAPISID", cookieStr) || readCookie("__Secure-3PAPISID", cookieStr);
  if (sapisid && getCfg("LOGGED_IN") === true) {
    const hash = await sha1Hex(`${nowSec} ${sapisid} ${origin}`);
    headers.Authorization = `SAPISIDHASH ${nowSec}_${hash}`;
    headers["X-Goog-AuthUser"] = String(getCfg("SESSION_INDEX") ?? 0);
    const pageId = getCfg("DELEGATED_SESSION_ID");
    if (pageId) headers["X-Goog-PageId"] = String(pageId);
  }
  return headers;
}

export async function innertube(endpoint, body = {}, opts = {}) {
  const rawCtx = ytcfgGet("INNERTUBE_CONTEXT");
  if (!rawCtx) agentFail("engine-not-ready", "INNERTUBE_CONTEXT unavailable");

  const mobile = Boolean(opts.mobile);
  const context = mobile
    ? {
        client: {
          clientName: "ANDROID_MUSIC",
          clientVersion: "7.21.50",
          hl: rawCtx.client?.hl || "en",
          gl: rawCtx.client?.gl || "US",
        },
        user: {},
      }
    : structuredClone(rawCtx);

  const headers = await buildInnertubeHeaders({ mobile });
  const key = ytcfgGet("INNERTUBE_API_KEY");
  const url = `/youtubei/v1/${endpoint}?prettyPrint=false${key ? `&key=${encodeURIComponent(key)}` : ""}`;

  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), opts.timeout ?? 12_000);
  try {
    const res = await fetch(url, {
      method: "POST",
      credentials: mobile ? "omit" : "include",
      headers,
      body: JSON.stringify({ context, ...body }),
      signal: controller.signal,
    });
    if (!res.ok) agentFail(`http-${res.status}`, `InnerTube HTTP ${res.status}`);
    return await res.json();
  } catch (err) {
    if (err?.name === "AbortError") agentFail("timeout", "InnerTube request timed out");
    throw err;
  } finally {
    clearTimeout(timer);
  }
}
