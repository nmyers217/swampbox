#include "ytm/stream.h"

#include "core/log.h"
#include "ytm/auth.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STREAM_CACHE_TTL_MS   (30ULL * 60ULL * 1000ULL)
#define STREAM_CACHE_MAX      128

typedef struct {
    char video_id[64];
    sb_resolved_stream_t stream;
    uint64_t fetched_ms;
    bool used;
} stream_cache_entry_t;

struct sb_stream_resolver {
    sb_innertube_t *innertube;
    sb_ejs_t *ejs;
    char fallback_origin[256];
    pthread_mutex_t mu;
    stream_cache_entry_t cache[STREAM_CACHE_MAX];
};

typedef struct {
    const char *name;
    const char *version;
    const char *make;
    const char *model;
    const char *os;
    const char *os_ver;
    const char *ua;
} fallback_profile_t;

static const fallback_profile_t FALLBACK_PROFILES[] = {
    {
        "IOS", "20.10.4", "Apple", "iPhone16,2", "iPhone", "18.3.0.22D63",
        "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_0 like Mac OS X)",
    },
    {
        "ANDROID_VR", "1.60.19", "Oculus", "Quest 3", "Android", "12L",
        "com.google.android.apps.youtube.vr.oculus/1.60.19 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip",
    },
};

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

void sb_resolved_stream_free(sb_resolved_stream_t *s) {
    if (!s) return;
    free(s->url);
    free(s->user_agent);
    free(s->mime);
    free(s->title);
    free(s->author);
    memset(s, 0, sizeof(*s));
}

bool sb_resolved_stream_clone(const sb_resolved_stream_t *src, sb_resolved_stream_t *dst) {
    memset(dst, 0, sizeof(*dst));
    if (!src) return false;
    dst->url = xstrdup(src->url ? src->url : "");
    dst->user_agent = xstrdup(src->user_agent ? src->user_agent : "");
    dst->itag = src->itag;
    dst->mime = xstrdup(src->mime ? src->mime : "audio/webm");
    dst->duration_secs = src->duration_secs;
    dst->has_loudness_db = src->has_loudness_db;
    dst->loudness_db = src->loudness_db;
    dst->title = xstrdup(src->title ? src->title : "");
    dst->author = xstrdup(src->author ? src->author : "");
    return dst->url != NULL;
}

void sb_resolved_stream_backfill_track(const sb_resolved_stream_t *s, sb_track_t *track) {
    if (!s || !track) return;
    if ((!track->title || !*track->title) && s->title && *s->title) {
        free(track->title);
        track->title = xstrdup(s->title);
    }
    if (track->artist_count == 0 && s->author && *s->author) {
        sb_track_add_artist(track, s->author, "");
    }
    if (track->duration <= 0.0 && s->duration_secs > 0.0) {
        track->duration = s->duration_secs;
    }
}

static bool decode_form_component(const char *s, size_t len, sb_buf_t *out) {
    sb_buf_t tmp;
    sb_buf_init(&tmp);
    for (size_t i = 0; i < len; i++) {
        sb_buf_append_ch(&tmp, s[i] == '+' ? ' ' : s[i]);
    }
    bool ok = sb_url_percent_decode_utf8(tmp.data ? tmp.data : "", out);
    sb_buf_free(&tmp);
    return ok;
}

bool sb_url_query_param(const char *url, const char *key, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!url || !key) return false;
    const char *q = strchr(url, '?');
    if (!q) return false;
    q++;
    const char *hash = strchr(q, '#');
    const char *end = hash ? hash : q + strlen(q);
    size_t klen = strlen(key);

    const char *p = q;
    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *seg_end = amp ? amp : end;
        const char *eq = memchr(p, '=', (size_t)(seg_end - p));
        size_t nk = eq ? (size_t)(eq - p) : (size_t)(seg_end - p);
        if (nk == klen && memcmp(p, key, klen) == 0) {
            if (!eq) return true;
            return decode_form_component(eq + 1, (size_t)(seg_end - (eq + 1)), out);
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

bool sb_url_set_query_param(const char *url, const char *key, const char *val,
                            bool encode_val, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!url || !key || !val) return false;

    sb_buf_t enc_val;
    sb_buf_init(&enc_val);
    if (encode_val) {
        sb_url_percent_encode_unreserved(val, &enc_val);
    } else {
        sb_buf_append_str(&enc_val, val);
    }

    const char *q = strchr(url, '?');
    if (!q) {
        bool ok = sb_buf_appendf(out, "%s?%s=%s", url, key, enc_val.data ? enc_val.data : "");
        sb_buf_free(&enc_val);
        return ok;
    }

    sb_buf_append(out, url, (size_t)(q - url) + 1);
    const char *p = q + 1;
    const char *hash = strchr(p, '#');
    const char *end = hash ? hash : p + strlen(p);
    size_t klen = strlen(key);
    bool replaced = false;
    bool first = true;

    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        const char *seg_end = amp ? amp : end;
        if (seg_end > p) {
            if (!first) sb_buf_append_ch(out, '&');
            first = false;
            const char *eq = memchr(p, '=', (size_t)(seg_end - p));
            size_t nk = eq ? (size_t)(eq - p) : (size_t)(seg_end - p);
            if (nk == klen && memcmp(p, key, klen) == 0) {
                sb_buf_appendf(out, "%s=%s", key, enc_val.data ? enc_val.data : "");
                replaced = true;
            } else {
                sb_buf_append(out, p, (size_t)(seg_end - p));
            }
        }
        if (!amp) break;
        p = amp + 1;
    }
    if (!replaced) {
        if (!first) sb_buf_append_ch(out, '&');
        sb_buf_appendf(out, "%s=%s", key, enc_val.data ? enc_val.data : "");
    }
    if (hash) sb_buf_append_str(out, hash);
    sb_buf_free(&enc_val);
    return true;
}

const sb_json_t *sb_stream_pick_best_format(const sb_json_t *formats_arr, bool require_direct_url) {
    if (!formats_arr || formats_arr->type != SB_JSON_ARR) return NULL;
    const sb_json_t *best = NULL;
    uint64_t best_score = 0;

    for (size_t i = 0; i < formats_arr->u.arr.len; i++) {
        const sb_json_t *f = formats_arr->u.arr.items[i];
        if (!f || f->type != SB_JSON_OBJ) continue;

        const char *u = sb_json_str(sb_json_obj_get(f, "url"), "");
        const char *sc = sb_json_str(sb_json_obj_get(f, "signatureCipher"), "");
        bool has_src = require_direct_url
                           ? (strncmp(u, "https://", 8) == 0 || strncmp(u, "http://", 7) == 0)
                           : (*u != '\0' || *sc != '\0');
        /* Match Rust strictness on require_direct_url unless localhost test */
        if (require_direct_url && strncmp(u, "https://", 8) != 0 && strncmp(u, "http://127.0.0.1", 16) != 0) {
            has_src = false;
        }
        const char *mime = sb_json_str(sb_json_obj_get(f, "mimeType"), "");
        if (!has_src || strncmp(mime, "audio/", 6) != 0) continue;

        uint64_t bitrate = 0;
        (void)sb_json_as_u64(sb_json_obj_get(f, "bitrate"), &bitrate);
        uint64_t bonus = strstr(mime, "opus") ? 20000ULL : 0ULL;
        uint64_t score = bitrate + bonus;
        if (!best || score >= best_score) {
            best = f;
            best_score = score;
        }
    }
    return best;
}

bool sb_stream_extract_loudness_db(const sb_json_t *player, const sb_json_t *best, double *out_db) {
    double v = 0.0;
    if (best && sb_json_as_f64(sb_json_obj_get(best, "loudnessDb"), &v) && isfinite(v)) {
        *out_db = v;
        return true;
    }
    if (player && sb_json_as_f64(sb_json_ptr(player, "/playerConfig/audioConfig/loudnessDb"), &v) && isfinite(v)) {
        *out_db = v;
        return true;
    }
    if (player) {
        const sb_json_t *abs_node = sb_json_ptr(player, "/playerConfig/audioConfig/trackAbsoluteLoudnessLkfs");
        if (!abs_node) abs_node = sb_json_ptr(player, "/playerConfig/audioConfig/perceptualLoudnessDb");
        double abs_v = 0.0;
        if (sb_json_as_f64(abs_node, &abs_v) && isfinite(abs_v)) {
            double target = -14.0;
            (void)sb_json_as_f64(sb_json_ptr(player, "/playerConfig/audioConfig/loudnessTargetLkfs"), &target);
            if (!isfinite(target)) target = -14.0;
            *out_db = abs_v - target;
            return true;
        }
    }
    return false;
}

static const sb_json_t *extract_best_format(const sb_json_t *val, const char *label,
                                            bool require_direct, sb_err_t *err) {
    const char *status = sb_json_str(sb_json_ptr(val, "/playabilityStatus/status"), "UNKNOWN");
    if (strcmp(status, "OK") != 0) {
        const char *reason = sb_json_str(sb_json_ptr(val, "/playabilityStatus/reason"), status);
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "%s unplayable (%s): %s", label, status, reason);
        return NULL;
    }
    const sb_json_t *formats = sb_json_ptr(val, "/streamingData/adaptiveFormats");
    if (!formats || formats->type != SB_JSON_ARR) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "missing adaptiveFormats");
        return NULL;
    }
    const sb_json_t *best = sb_stream_pick_best_format(formats, require_direct);
    if (!best) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "no audio formats");
    }
    return best;
}

static bool extract_cipher_or_url(const sb_json_t *fmt, sb_buf_t *out_url,
                                  sb_buf_t *out_sig, bool *has_sig,
                                  char sp_out[32], sb_err_t *err) {
    sb_buf_clear(out_url);
    sb_buf_clear(out_sig);
    *has_sig = false;
    snprintf(sp_out, 32, "sig");

    const char *u = sb_json_str(sb_json_obj_get(fmt, "url"), "");
    if (strncmp(u, "https://", 8) == 0 || strncmp(u, "http://127.0.0.1", 16) == 0) {
        sb_buf_append_str(out_url, u);
        return true;
    }
    const char *cipher = sb_json_str(sb_json_obj_get(fmt, "signatureCipher"), "");
    if (*cipher) {
        const char *p = cipher;
        sb_buf_t kbuf, vbuf;
        sb_buf_init(&kbuf);
        sb_buf_init(&vbuf);
        while (*p) {
            const char *amp = strchr(p, '&');
            size_t slen = amp ? (size_t)(amp - p) : strlen(p);
            const char *eq = memchr(p, '=', slen);
            size_t klen = eq ? (size_t)(eq - p) : slen;
            decode_form_component(p, klen, &kbuf);
            if (eq) {
                decode_form_component(eq + 1, slen - klen - 1, &vbuf);
            } else {
                sb_buf_clear(&vbuf);
            }
            if (kbuf.data) {
                if (strcmp(kbuf.data, "url") == 0 && vbuf.data) {
                    sb_buf_clear(out_url);
                    sb_buf_append(out_url, vbuf.data, vbuf.len);
                } else if (strcmp(kbuf.data, "s") == 0 && vbuf.data) {
                    sb_buf_clear(out_sig);
                    sb_buf_append(out_sig, vbuf.data, vbuf.len);
                    *has_sig = true;
                } else if (strcmp(kbuf.data, "sp") == 0 && vbuf.data && vbuf.len > 0) {
                    snprintf(sp_out, 32, "%s", vbuf.data);
                }
            }
            if (!amp) break;
            p = amp + 1;
        }
        sb_buf_free(&kbuf);
        sb_buf_free(&vbuf);
        if (out_url->data && (strncmp(out_url->data, "https://", 8) == 0 ||
                              strncmp(out_url->data, "http://127.0.0.1", 16) == 0)) {
            return true;
        }
    }
    sb_err_set(err, SB_ERR_AUDIO_FAILED, "format missing url and signatureCipher");
    return false;
}

static void build_resolved_stream(const sb_json_t *player, const sb_json_t *best,
                                  const char *url, const char *ua, sb_resolved_stream_t *out) {
    memset(out, 0, sizeof(*out));
    out->url = xstrdup(url);
    out->user_agent = xstrdup(ua);
    uint64_t itag = 0;
    (void)sb_json_as_u64(sb_json_obj_get(best, "itag"), &itag);
    out->itag = (uint32_t)itag;
    out->mime = xstrdup(sb_json_str(sb_json_obj_get(best, "mimeType"), "audio/webm"));

    const char *ls = sb_json_str(sb_json_ptr(player, "/videoDetails/lengthSeconds"), "");
    if (*ls) {
        out->duration_secs = strtod(ls, NULL);
    } else {
        const char *ams = sb_json_str(sb_json_obj_get(best, "approxDurationMs"), "");
        if (*ams) out->duration_secs = strtod(ams, NULL) / 1000.0;
    }

    out->has_loudness_db = sb_stream_extract_loudness_db(player, best, &out->loudness_db);
    out->title = xstrdup(sb_json_str(sb_json_ptr(player, "/videoDetails/title"), ""));
    out->author = xstrdup(sb_json_str(sb_json_ptr(player, "/videoDetails/author"), ""));
}

static bool fetch_web_remix_ejs(sb_stream_resolver_t *r, const char *video_id,
                                sb_resolved_stream_t *out, sb_err_t *err) {
    sb_buf_t cookies;
    sb_buf_init(&cookies);
    if (r->innertube->auth) {
        sb_auth_cookie_header_for(r->innertube->auth, "music.youtube.com", &cookies);
    }

    sb_player_meta_t meta;
    bool ok = sb_ejs_ensure_player(r->ejs, r->innertube->http, r->innertube->origin,
                                   cookies.data ? cookies.data : "", &meta, err);
    sb_buf_free(&cookies);
    if (!ok) return false;

    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "videoId", video_id);
    sb_jw_key(&jw, "playbackContext");
    sb_jw_obj_begin(&jw);
    sb_jw_key(&jw, "contentPlaybackContext");
    sb_jw_obj_begin(&jw);
    sb_jw_kv_u64(&jw, "signatureTimestamp", meta.sts);
    sb_jw_obj_end(&jw);
    sb_jw_obj_end(&jw);
    sb_jw_kv_bool(&jw, "contentCheckOk", true);
    sb_jw_kv_bool(&jw, "racyCheckOk", true);
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 32768);
    sb_json_t *val = NULL;
    ok = sb_innertube_call(r->innertube, "player", body.data, 12, &arena, &val, err);
    sb_buf_free(&body);
    if (!ok) {
        if (err) err->code = SB_ERR_AUDIO_FAILED;
        sb_arena_free(&arena);
        return false;
    }

    const sb_json_t *best = extract_best_format(val, "web player", false, err);
    if (!best) {
        sb_arena_free(&arena);
        return false;
    }

    sb_buf_t url_buf, sig_buf, n_buf, tmp_url;
    sb_buf_init(&url_buf);
    sb_buf_init(&sig_buf);
    sb_buf_init(&n_buf);
    sb_buf_init(&tmp_url);
    bool has_sig = false;
    char sp_name[32];

    if (!extract_cipher_or_url(best, &url_buf, &sig_buf, &has_sig, sp_name, err)) {
        sb_buf_free(&url_buf); sb_buf_free(&sig_buf); sb_buf_free(&n_buf); sb_buf_free(&tmp_url);
        sb_arena_free(&arena);
        return false;
    }

    bool has_n = sb_url_query_param(url_buf.data, "n", &n_buf) && n_buf.len > 0;
    char *solved_n = NULL, *solved_sig = NULL;
    ok = sb_ejs_solve(r->ejs, &meta,
                      has_n ? n_buf.data : NULL,
                      has_sig ? sig_buf.data : NULL,
                      &solved_n, &solved_sig, err);
    if (!ok) {
        free(solved_n); free(solved_sig);
        sb_buf_free(&url_buf); sb_buf_free(&sig_buf); sb_buf_free(&n_buf); sb_buf_free(&tmp_url);
        sb_arena_free(&arena);
        return false;
    }

    if (solved_n) {
        sb_url_set_query_param(url_buf.data, "n", solved_n, true, &tmp_url);
        sb_buf_clear(&url_buf);
        sb_buf_append(&url_buf, tmp_url.data, tmp_url.len);
        free(solved_n);
    }
    if (solved_sig) {
        sb_url_set_query_param(url_buf.data, sp_name, solved_sig, false, &tmp_url);
        sb_buf_clear(&url_buf);
        sb_buf_append(&url_buf, tmp_url.data, tmp_url.len);
        free(solved_sig);
    }

    build_resolved_stream(val, best, url_buf.data, SB_CHROME_UA, out);
    SB_DEBUG("stream", "resolved %s via WEB_REMIX+EJS: itag=%u mime=%s",
             video_id, out->itag, out->mime);

    sb_buf_free(&url_buf); sb_buf_free(&sig_buf); sb_buf_free(&n_buf); sb_buf_free(&tmp_url);
    sb_arena_free(&arena);
    return true;
}

static bool fetch_from_profile(sb_stream_resolver_t *r, const char *video_id,
                               const fallback_profile_t *p, sb_resolved_stream_t *out,
                               sb_err_t *err) {
    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_key(&jw, "context");
    sb_jw_obj_begin(&jw);
    sb_jw_key(&jw, "client");
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "clientName", p->name);
    sb_jw_kv_str(&jw, "clientVersion", p->version);
    sb_jw_kv_str(&jw, "deviceMake", p->make);
    sb_jw_kv_str(&jw, "deviceModel", p->model);
    sb_jw_kv_str(&jw, "osName", p->os);
    sb_jw_kv_str(&jw, "osVersion", p->os_ver);
    sb_jw_kv_str(&jw, "hl", "en");
    sb_jw_kv_str(&jw, "gl", "US");
    sb_jw_obj_end(&jw);
    sb_jw_obj_end(&jw);
    sb_jw_kv_str(&jw, "videoId", video_id);
    sb_jw_kv_bool(&jw, "contentCheckOk", true);
    sb_jw_kv_bool(&jw, "racyCheckOk", true);
    sb_jw_obj_end(&jw);

    char url[384];
    snprintf(url, sizeof(url), "%s/youtubei/v1/player?prettyPrint=false", r->fallback_origin);
    sb_http_hdr_t hdrs[2] = {
        { .name = "User-Agent", .value = (char *)p->ua },
        { .name = "Content-Type", .value = "application/json" },
    };
    sb_http_req_t req = {
        .method = "POST",
        .url = url,
        .headers = hdrs,
        .header_count = 2,
        .body = body.data,
        .body_len = body.len,
        .timeout_ms = 12000U,
        .accept_gzip = true,
    };

    sb_http_resp_t resp;
    bool ok = sb_http_send(r->innertube->http, &req, &resp);
    sb_buf_free(&body);
    if (!ok || !sb_http_resp_is_success(&resp)) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "player HTTP %u: %s",
                   (unsigned)resp.status, resp.error);
        sb_http_resp_free(&resp);
        return false;
    }

    sb_arena_t arena;
    sb_arena_init(&arena, 32768);
    sb_json_t *val = sb_json_parse(&arena, resp.body.data ? resp.body.data : "",
                                   resp.body.len, NULL, 0);
    sb_http_resp_free(&resp);
    if (!val) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "player json parse failed");
        sb_arena_free(&arena);
        return false;
    }

    const sb_json_t *best = extract_best_format(val, "player", true, err);
    if (!best) {
        sb_arena_free(&arena);
        return false;
    }
    const char *surl = sb_json_str(sb_json_obj_get(best, "url"), "");
    build_resolved_stream(val, best, surl, p->ua, out);
    SB_DEBUG("stream", "resolved %s via %s: itag=%u mime=%s", video_id, p->name, out->itag, out->mime);
    sb_arena_free(&arena);
    return true;
}

sb_stream_resolver_t *sb_stream_resolver_new(sb_innertube_t *innertube, sb_ejs_t *ejs) {
    sb_stream_resolver_t *r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->innertube = innertube;
    r->ejs = ejs;
    snprintf(r->fallback_origin, sizeof(r->fallback_origin), "https://www.youtube.com");
    pthread_mutex_init(&r->mu, NULL);
    return r;
}

void sb_stream_resolver_free(sb_stream_resolver_t *r) {
    if (!r) return;
    pthread_mutex_lock(&r->mu);
    for (size_t i = 0; i < STREAM_CACHE_MAX; i++) {
        if (r->cache[i].used) sb_resolved_stream_free(&r->cache[i].stream);
    }
    pthread_mutex_unlock(&r->mu);
    pthread_mutex_destroy(&r->mu);
    free(r);
}

void sb_stream_resolver_set_fallback_origin(sb_stream_resolver_t *r, const char *origin) {
    if (!r || !origin || !*origin) return;
    snprintf(r->fallback_origin, sizeof(r->fallback_origin), "%s", origin);
}

void sb_stream_resolver_invalidate(sb_stream_resolver_t *r, const char *video_id) {
    if (!r || !video_id) return;
    pthread_mutex_lock(&r->mu);
    for (size_t i = 0; i < STREAM_CACHE_MAX; i++) {
        if (r->cache[i].used && strcmp(r->cache[i].video_id, video_id) == 0) {
            sb_resolved_stream_free(&r->cache[i].stream);
            r->cache[i].used = false;
        }
    }
    pthread_mutex_unlock(&r->mu);
}

void sb_stream_resolver_clear_cache(sb_stream_resolver_t *r) {
    if (!r) return;
    pthread_mutex_lock(&r->mu);
    for (size_t i = 0; i < STREAM_CACHE_MAX; i++) {
        if (r->cache[i].used) {
            sb_resolved_stream_free(&r->cache[i].stream);
            r->cache[i].used = false;
        }
    }
    pthread_mutex_unlock(&r->mu);
    if (r->ejs) sb_ejs_invalidate(r->ejs);
}

bool sb_stream_resolve(sb_stream_resolver_t *r, const char *video_id,
                       sb_resolved_stream_t *out, sb_err_t *err) {
    memset(out, 0, sizeof(*out));
    if (!r || !video_id || !*video_id) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "invalid video_id");
        return false;
    }

    uint64_t now = sb_monotonic_ms();
    pthread_mutex_lock(&r->mu);
    for (size_t i = 0; i < STREAM_CACHE_MAX; i++) {
        if (r->cache[i].used && strcmp(r->cache[i].video_id, video_id) == 0 &&
            (now - r->cache[i].fetched_ms) < STREAM_CACHE_TTL_MS) {
            bool ok = sb_resolved_stream_clone(&r->cache[i].stream, out);
            pthread_mutex_unlock(&r->mu);
            return ok;
        }
    }
    pthread_mutex_unlock(&r->mu);

    sb_err_t last_err;
    sb_err_clear(&last_err);
    bool resolved = fetch_web_remix_ejs(r, video_id, out, &last_err);
    if (!resolved) {
        SB_WARN("stream", "WEB_REMIX+EJS resolve failed for %s: %s", video_id, last_err.message);
        sb_ejs_invalidate(r->ejs);
        for (size_t i = 0; i < sizeof(FALLBACK_PROFILES) / sizeof(FALLBACK_PROFILES[0]); i++) {
            sb_err_t ferr;
            sb_err_clear(&ferr);
            if (fetch_from_profile(r, video_id, &FALLBACK_PROFILES[i], out, &ferr)) {
                resolved = true;
                break;
            }
            SB_WARN("stream", "stream resolve (%s) failed for %s: %s",
                    FALLBACK_PROFILES[i].name, video_id, ferr.message);
            last_err = ferr;
        }
    }

    if (!resolved) {
        if (err) {
            if (last_err.message[0]) *err = last_err;
            else sb_err_set(err, SB_ERR_AUDIO_FAILED, "no playable audio stream for %s", video_id);
        }
        return false;
    }

    if (strlen(video_id) < sizeof(r->cache[0].video_id)) {
        pthread_mutex_lock(&r->mu);
        size_t slot = STREAM_CACHE_MAX;
        uint64_t oldest = UINT64_MAX;
        size_t oldest_idx = 0;
        for (size_t i = 0; i < STREAM_CACHE_MAX; i++) {
            if (!r->cache[i].used || strcmp(r->cache[i].video_id, video_id) == 0 ||
                (now - r->cache[i].fetched_ms) >= STREAM_CACHE_TTL_MS) {
                slot = i;
                break;
            }
            if (r->cache[i].fetched_ms < oldest) {
                oldest = r->cache[i].fetched_ms;
                oldest_idx = i;
            }
        }
        if (slot == STREAM_CACHE_MAX) slot = oldest_idx;
        if (r->cache[slot].used) sb_resolved_stream_free(&r->cache[slot].stream);
        r->cache[slot].used = sb_resolved_stream_clone(out, &r->cache[slot].stream);
        snprintf(r->cache[slot].video_id, sizeof(r->cache[slot].video_id), "%s", video_id);
        r->cache[slot].fetched_ms = sb_monotonic_ms();
        pthread_mutex_unlock(&r->mu);
    }
    return true;
}
