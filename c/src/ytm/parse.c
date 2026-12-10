#include "ytm/parse.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static char *xstrndup(const char *s, size_t n) {
    char *p = malloc(n + 1);
    if (p) {
        if (n > 0) memcpy(p, s, n);
        p[n] = '\0';
    }
    return p;
}

static bool is_radio_id(const char *id) {
    return id && id[0] == 'R' && id[1] == 'D';
}

const char *sb_parse_search_filter_params(sb_search_filter_t filter) {
    switch (filter) {
    case SB_SEARCH_SONGS:     return "EgWKAQIIAWoKEAkQBRAKEAMQBA==";
    case SB_SEARCH_VIDEOS:    return "EgWKAQIQAWoKEAkQBRAKEAMQBA==";
    case SB_SEARCH_ALBUMS:    return "EgWKAQIYAWoKEAkQBRAKEAMQBA==";
    case SB_SEARCH_ARTISTS:   return "EgWKAQIgAWoKEAkQBRAKEAMQBA==";
    case SB_SEARCH_PLAYLISTS: return "EgeKAQQoAEABagoQAxAEEAoQCRAF";
    }
    return "";
}

const char *sb_parse_library_browse_id(sb_library_section_t section) {
    switch (section) {
    case SB_LIB_PLAYLISTS: return "FEmusic_liked_playlists";
    case SB_LIB_SONGS:     return "VLLM";
    case SB_LIB_ALBUMS:    return "FEmusic_liked_albums";
    case SB_LIB_ARTISTS:   return "FEmusic_library_corpus_track_artists";
    case SB_LIB_HISTORY:   return "FEmusic_history";
    }
    return "";
}

/* ---------- JSON traversal helpers ---------- */

static const char *jstr(const sb_json_t *v, const char *key) {
    return sb_json_str(sb_json_obj_get(v, key), "");
}

static const sb_json_t *jarr(const sb_json_t *v, const char *key) {
    const sb_json_t *a = sb_json_obj_get(v, key);
    return (a && a->type == SB_JSON_ARR) ? a : NULL;
}

static void jtext(const sb_json_t *node, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!node) return;
    if (node->type == SB_JSON_STR) {
        sb_buf_append(out, node->u.s.ptr, node->u.s.len);
        return;
    }
    const char *st = NULL;
    size_t stlen = 0;
    if (sb_json_as_str(sb_json_obj_get(node, "simpleText"), &st, &stlen) ||
        sb_json_as_str(sb_json_obj_get(node, "content"), &st, &stlen)) {
        sb_buf_append(out, st, stlen);
        return;
    }
    const sb_json_t *runs = jarr(node, "runs");
    if (!runs) return;
    for (size_t i = 0; i < runs->u.arr.len; i++) {
        const char *t = NULL;
        size_t tlen = 0;
        if (sb_json_as_str(sb_json_obj_get(runs->u.arr.items[i], "text"), &t, &tlen)) {
            sb_buf_append(out, t, tlen);
        }
    }
}

typedef struct {
    const sb_json_t **items;
    size_t len;
    size_t cap;
} node_vec_t;

static void node_vec_push(node_vec_t *v, const sb_json_t *n) {
    if (v->len == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 16;
        const sb_json_t **p = realloc(v->items, nc * sizeof(*p));
        if (!p) return;
        v->items = p;
        v->cap = nc;
    }
    v->items[v->len++] = n;
}

static void collect_rec(const sb_json_t *obj, const char *key, size_t klen,
                        node_vec_t *out, int depth) {
    if (!obj || depth > 18) return;
    if (obj->type == SB_JSON_ARR) {
        for (size_t i = 0; i < obj->u.arr.len; i++) {
            collect_rec(obj->u.arr.items[i], key, klen, out, depth + 1);
        }
    } else if (obj->type == SB_JSON_OBJ) {
        for (size_t i = 0; i < obj->u.obj.len; i++) {
            const sb_json_kv_t *kv = &obj->u.obj.entries[i];
            if (kv->key_len == klen && memcmp(kv->key, key, klen) == 0 &&
                kv->val && kv->val->type != SB_JSON_NULL) {
                node_vec_push(out, kv->val);
            }
        }
        for (size_t i = 0; i < obj->u.obj.len; i++) {
            const sb_json_t *val = obj->u.obj.entries[i].val;
            if (val && (val->type == SB_JSON_OBJ || val->type == SB_JSON_ARR)) {
                collect_rec(val, key, klen, out, depth + 1);
            }
        }
    }
}

static void collect_nodes(const sb_json_t *obj, const char *key, node_vec_t *out) {
    memset(out, 0, sizeof(*out));
    collect_rec(obj, key, strlen(key), out, 0);
}

static const sb_json_t *first_rec(const sb_json_t *obj, const char *key, size_t klen, int depth) {
    if (!obj || depth > 18) return NULL;
    if (obj->type == SB_JSON_ARR) {
        for (size_t i = 0; i < obj->u.arr.len; i++) {
            const sb_json_t *f = first_rec(obj->u.arr.items[i], key, klen, depth + 1);
            if (f) return f;
        }
    } else if (obj->type == SB_JSON_OBJ) {
        for (size_t i = 0; i < obj->u.obj.len; i++) {
            const sb_json_kv_t *kv = &obj->u.obj.entries[i];
            if (kv->key_len == klen && memcmp(kv->key, key, klen) == 0 &&
                kv->val && kv->val->type != SB_JSON_NULL) {
                return kv->val;
            }
        }
        for (size_t i = 0; i < obj->u.obj.len; i++) {
            const sb_json_t *val = obj->u.obj.entries[i].val;
            if (val && (val->type == SB_JSON_OBJ || val->type == SB_JSON_ARR)) {
                const sb_json_t *f = first_rec(val, key, klen, depth + 1);
                if (f) return f;
            }
        }
    }
    return NULL;
}

static const sb_json_t *first_node(const sb_json_t *obj, const char *key) {
    return first_rec(obj, key, strlen(key), 0);
}

/* ---------- String / URL / Duration helpers ---------- */

static const char *page_kind(const sb_json_t *be) {
    const char *pt = sb_json_str(
        sb_json_ptr(be, "/browseEndpointContextSupportedConfigs/browseEndpointContextMusicConfig/pageType"),
        "");
    if (strcmp(pt, "MUSIC_PAGE_TYPE_ALBUM") == 0) return "album";
    if (strcmp(pt, "MUSIC_PAGE_TYPE_ARTIST") == 0 ||
        strcmp(pt, "MUSIC_PAGE_TYPE_USER_CHANNEL") == 0) return "artist";
    if (strcmp(pt, "MUSIC_PAGE_TYPE_PLAYLIST") == 0) return "playlist";
    if (strcmp(pt, "MUSIC_PAGE_TYPE_PODCAST_SHOW_DETAIL_PAGE") == 0) return "podcast";
    return "";
}

static const char *video_kind(const sb_json_t *we) {
    const char *vt = sb_json_str(
        sb_json_ptr(we, "/watchEndpointMusicSupportedConfigs/watchEndpointMusicConfig/musicVideoType"),
        "");
    if (strcmp(vt, "MUSIC_VIDEO_TYPE_OMV") == 0 ||
        strcmp(vt, "MUSIC_VIDEO_TYPE_UGC") == 0) return "video";
    if (strcmp(vt, "MUSIC_VIDEO_TYPE_PODCAST_EPISODE") == 0) return "episode";
    return "song";
}

void sb_parse_sized_image(const char *raw_url, uint32_t px, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!raw_url || !*raw_url) return;
    if (!strstr(raw_url, "googleusercontent.com") && !strstr(raw_url, "ggpht.com")) {
        sb_buf_append_str(out, raw_url);
        return;
    }

    const char *pw = strstr(raw_url, "=w");
    if (pw) {
        const char *p = pw + 2;
        size_t dw = 0;
        while (isdigit((unsigned char)p[dw])) dw++;
        if (dw > 0 && p[dw] == '-' && p[dw + 1] == 'h') {
            size_t dh = 0;
            while (isdigit((unsigned char)p[dw + 2 + dh])) dh++;
            if (dh > 0) {
                const char *tail = strchr(p + dw + 2 + dh, '&');
                sb_buf_append(out, raw_url, (size_t)(pw - raw_url));
                sb_buf_appendf(out, "=w%u-h%u-l90-rj%s", px, px, tail ? tail : "");
                return;
            }
        }
    }

    const char *ps = strstr(raw_url, "=s");
    if (ps) {
        const char *p = ps + 2;
        size_t d = 0;
        while (isdigit((unsigned char)p[d])) d++;
        if (d > 0) {
            const char *tail = strchr(p + d, '&');
            sb_buf_append(out, raw_url, (size_t)(ps - raw_url));
            sb_buf_appendf(out, "=s%u-c-k-c0x00ffffff-no-rj%s", px, tail ? tail : "");
            return;
        }
    }

    sb_buf_append_str(out, raw_url);
}

static const sb_json_t *thumbs_of(const sb_json_t *holder) {
    if (!holder) return NULL;
    const sb_json_t *a = sb_json_ptr(holder, "/musicThumbnailRenderer/thumbnail/thumbnails");
    if (!a) a = sb_json_ptr(holder, "/croppedSquareThumbnailRenderer/thumbnail/thumbnails");
    if (!a) a = sb_json_obj_get(holder, "thumbnails");
    return (a && a->type == SB_JSON_ARR) ? a : NULL;
}

static void best_thumb(const sb_json_t *thumbs, uint32_t px, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!thumbs || thumbs->type != SB_JSON_ARR) return;

    const char *best_ge_url = NULL;
    uint32_t best_ge_w = UINT32_MAX;
    const char *largest_url = NULL;
    uint32_t largest_w = 0;

    for (size_t i = 0; i < thumbs->u.arr.len; i++) {
        const sb_json_t *t = thumbs->u.arr.items[i];
        const char *url = jstr(t, "url");
        if (!*url) continue;
        uint64_t w64 = 0;
        (void)sb_json_as_u64(sb_json_obj_get(t, "width"), &w64);
        uint32_t w = (uint32_t)w64;
        if (w >= px && (!best_ge_url || w < best_ge_w)) {
            best_ge_url = url;
            best_ge_w = w;
        }
        if (!largest_url || w >= largest_w) {
            largest_url = url;
            largest_w = w;
        }
    }
    const char *chosen = best_ge_url ? best_ge_url : largest_url;
    if (chosen) {
        sb_parse_sized_image(chosen, px, out);
    }
}

uint64_t sb_parse_seconds(const char *raw) {
    if (!raw) return 0;
    while (*raw && isspace((unsigned char)*raw)) raw++;
    size_t len = strlen(raw);
    while (len > 0 && isspace((unsigned char)raw[len - 1])) len--;
    if (len == 0) return 0;

    size_t count = 0;
    uint64_t acc = 0;
    const char *p = raw;
    const char *end = raw + len;

    while (p <= end) {
        const char *colon = memchr(p, ':', (size_t)(end - p));
        const char *seg_end = colon ? colon : end;
        size_t slen = (size_t)(seg_end - p);
        if (count >= 3 || slen == 0 || (count > 0 && slen != 2)) return 0;
        uint64_t v = 0;
        for (size_t i = 0; i < slen; i++) {
            if (!isdigit((unsigned char)p[i])) return 0;
            v = v * 10 + (uint64_t)(p[i] - '0');
        }
        acc = acc * 60 + v;
        count++;
        if (!colon) break;
        p = colon + 1;
    }
    return count >= 2 ? acc : 0;
}

/* ---------- Runs & Segment helpers ---------- */

typedef struct {
    const sb_json_t **runs;
    size_t len;
    size_t cap;
    bool owned_sep;
} run_list_t;

static const sb_json_t SEP_RUN_TEXT = {
    .type = SB_JSON_STR,
    .u.s = { .ptr = " \xE2\x80\xA2 ", .len = 5 }
};
static sb_json_kv_t SEP_RUN_KV = {
    .key = "text", .key_len = 4, .val = (sb_json_t *)&SEP_RUN_TEXT
};
static const sb_json_t SEP_RUN_NODE = {
    .type = SB_JSON_OBJ,
    .u.obj = { .entries = &SEP_RUN_KV, .len = 1 }
};

static void run_list_push(run_list_t *rl, const sb_json_t *r) {
    if (rl->len == rl->cap) {
        size_t nc = rl->cap ? rl->cap * 2 : 16;
        const sb_json_t **p = realloc(rl->runs, nc * sizeof(*p));
        if (!p) return;
        rl->runs = p;
        rl->cap = nc;
    }
    rl->runs[rl->len++] = r;
}

static void run_list_from_arr(run_list_t *rl, const sb_json_t *arr) {
    memset(rl, 0, sizeof(*rl));
    if (!arr || arr->type != SB_JSON_ARR) return;
    for (size_t i = 0; i < arr->u.arr.len; i++) {
        run_list_push(rl, arr->u.arr.items[i]);
    }
}

static void run_list_free(run_list_t *rl) {
    free(rl->runs);
    memset(rl, 0, sizeof(*rl));
}

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} str_vec_t;

static void str_vec_free(str_vec_t *v) {
    for (size_t i = 0; i < v->len; i++) free(v->items[i]);
    free(v->items);
    memset(v, 0, sizeof(*v));
}

static bool str_vec_contains(const str_vec_t *v, const char *s) {
    for (size_t i = 0; i < v->len; i++) {
        if (strcmp(v->items[i], s) == 0) return true;
    }
    return false;
}

static void str_vec_push(str_vec_t *v, const char *s, size_t len) {
    if (v->len == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 8;
        char **p = realloc(v->items, nc * sizeof(*p));
        if (!p) return;
        v->items = p;
        v->cap = nc;
    }
    v->items[v->len++] = xstrndup(s, len);
}

static bool is_bullet_trimmed(const char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
    return (len == 3 && memcmp(s, "\xE2\x80\xA2", 3) == 0) ||
           (len == 2 && memcmp(s, "\xC2\xB7", 2) == 0);
}

static void push_trimmed_buf(str_vec_t *out, const sb_buf_t *cur) {
    if (!cur->data || cur->len == 0) return;
    const char *s = cur->data;
    const char *e = cur->data + cur->len;
    while (s < e && isspace((unsigned char)*s)) s++;
    while (e > s && isspace((unsigned char)e[-1])) e--;
    if (e > s) str_vec_push(out, s, (size_t)(e - s));
}

static void segment_texts(const run_list_t *rl, str_vec_t *out) {
    memset(out, 0, sizeof(*out));
    sb_buf_t cur;
    sb_buf_init(&cur);
    for (size_t i = 0; i < rl->len; i++) {
        const char *raw = jstr(rl->runs[i], "text");
        if (is_bullet_trimmed(raw)) {
            push_trimmed_buf(out, &cur);
            sb_buf_clear(&cur);
        } else {
            sb_buf_append_str(&cur, raw);
        }
    }
    push_trimmed_buf(out, &cur);
    sb_buf_free(&cur);
}

static void join_segments(const run_list_t *rl, sb_buf_t *out) {
    sb_buf_clear(out);
    str_vec_t segs;
    segment_texts(rl, &segs);
    for (size_t i = 0; i < segs.len; i++) {
        if (i > 0) sb_buf_append_str(out, " \xC2\xB7 ");
        sb_buf_append_str(out, segs.items[i]);
    }
    str_vec_free(&segs);
}

typedef struct {
    sb_track_ref_t *items;
    size_t len;
    size_t cap;
} ref_vec_t;

static void ref_vec_free(ref_vec_t *v) {
    for (size_t i = 0; i < v->len; i++) {
        free(v->items[i].name);
        free(v->items[i].id);
    }
    free(v->items);
    memset(v, 0, sizeof(*v));
}

static void ref_vec_push(ref_vec_t *v, const char *name, const char *id) {
    if (v->len == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 4;
        sb_track_ref_t *p = realloc(v->items, nc * sizeof(*p));
        if (!p) return;
        v->items = p;
        v->cap = nc;
    }
    v->items[v->len].name = xstrdup(name ? name : "");
    v->items[v->len].id = xstrdup(id ? id : "");
    v->len++;
}

static void ref_vec_clone(const ref_vec_t *src, ref_vec_t *dst) {
    memset(dst, 0, sizeof(*dst));
    for (size_t i = 0; i < src->len; i++) {
        ref_vec_push(dst, src->items[i].name, src->items[i].id);
    }
}

static void linked_refs(const run_list_t *rl, const char *want_kind, ref_vec_t *out) {
    memset(out, 0, sizeof(*out));
    str_vec_t seen = { 0 };
    for (size_t i = 0; i < rl->len; i++) {
        const sb_json_t *be = sb_json_ptr(rl->runs[i], "/navigationEndpoint/browseEndpoint");
        if (!be) continue;
        const char *id = jstr(be, "browseId");
        const char *raw_name = jstr(rl->runs[i], "text");
        while (*raw_name && isspace((unsigned char)*raw_name)) raw_name++;
        size_t nlen = strlen(raw_name);
        while (nlen > 0 && isspace((unsigned char)raw_name[nlen - 1])) nlen--;
        if (!*id || nlen == 0 || strcmp(page_kind(be), want_kind) != 0) continue;
        if (str_vec_contains(&seen, id)) continue;
        str_vec_push(&seen, id, strlen(id));
        char *trimmed = xstrndup(raw_name, nlen);
        ref_vec_push(out, trimmed, id);
        free(trimmed);
    }
    str_vec_free(&seen);
}

static void fallback_first_artist(const run_list_t *rl, ref_vec_t *out) {
    linked_refs(rl, "artist", out);
    if (out->len == 0) {
        str_vec_t segs;
        segment_texts(rl, &segs);
        if (segs.len > 0) {
            ref_vec_push(out, segs.items[0], "");
        }
        str_vec_free(&segs);
    }
}

static bool first_album_ref(const run_list_t *rl, sb_track_ref_t *out) {
    memset(out, 0, sizeof(*out));
    ref_vec_t albs;
    linked_refs(rl, "album", &albs);
    bool ok = false;
    if (albs.len > 0) {
        out->name = albs.items[0].name;
        out->id = albs.items[0].id;
        albs.items[0].name = albs.items[0].id = NULL;
        ok = true;
    }
    ref_vec_free(&albs);
    return ok;
}

/* ---------- Endpoint & Radio helpers ---------- */

static const sb_json_t *first_watch_endpoint(const sb_json_t *obj) {
    if (!obj) return NULL;
    node_vec_t eps;
    collect_nodes(obj, "watchEndpoint", &eps);
    const sb_json_t *found = NULL;
    for (size_t i = 0; i < eps.len; i++) {
        if (*jstr(eps.items[i], "videoId")) {
            found = eps.items[i];
            break;
        }
    }
    free(eps.items);
    return found;
}

static const sb_json_t *first_playlist_play(const sb_json_t *obj) {
    if (!obj) return NULL;
    const sb_json_t *radio_fb = NULL;
    static const char *const KEYS[2] = { "watchPlaylistEndpoint", "watchEndpoint" };
    for (int k = 0; k < 2; k++) {
        node_vec_t eps;
        collect_nodes(obj, KEYS[k], &eps);
        for (size_t i = 0; i < eps.len; i++) {
            const char *pl = jstr(eps.items[i], "playlistId");
            if (!*pl) continue;
            if (!is_radio_id(pl)) {
                const sb_json_t *res = eps.items[i];
                free(eps.items);
                return res;
            }
            if (!radio_fb) radio_fb = eps.items[i];
        }
        free(eps.items);
    }
    return radio_fb;
}

static char *resolve_playlist_id(const char *kind, const char *browse_id, const sb_json_t *play_ep) {
    const char *pl = play_ep ? jstr(play_ep, "playlistId") : "";
    if (*pl && !is_radio_id(pl)) return xstrdup(pl);
    if (strcmp(kind, "playlist") == 0 && strncmp(browse_id, "VL", 2) == 0) {
        return xstrdup(browse_id + 2);
    }
    return xstrdup(pl);
}

static char *endpoint_ref_json(const sb_json_t *ep) {
    if (!ep) return NULL;
    const char *pl = jstr(ep, "playlistId");
    if (!*pl) return NULL;
    sb_buf_t b;
    sb_buf_init(&b);
    sb_jw_t jw;
    sb_jw_init(&jw, &b, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "videoId", jstr(ep, "videoId"));
    sb_jw_kv_str(&jw, "playlistId", pl);
    sb_jw_kv_str(&jw, "params", jstr(ep, "params"));
    sb_jw_obj_end(&jw);
    return sb_buf_detach(&b, NULL);
}

static char *find_radio_ref_json(const sb_json_t *container) {
    if (!container) return NULL;
    node_vec_t eps;
    collect_nodes(container, "watchEndpoint", &eps);
    for (size_t i = 0; i < eps.len; i++) {
        if (is_radio_id(jstr(eps.items[i], "playlistId"))) {
            char *r = endpoint_ref_json(eps.items[i]);
            free(eps.items);
            return r;
        }
    }
    free(eps.items);

    collect_nodes(container, "watchPlaylistEndpoint", &eps);
    for (size_t i = 0; i < eps.len; i++) {
        const char *pl = jstr(eps.items[i], "playlistId");
        if (is_radio_id(pl)) {
            sb_buf_t b;
            sb_buf_init(&b);
            sb_jw_t jw;
            sb_jw_init(&jw, &b, false);
            sb_jw_obj_begin(&jw);
            sb_jw_kv_str(&jw, "playlistId", pl);
            sb_jw_kv_str(&jw, "params", jstr(eps.items[i], "params"));
            sb_jw_obj_end(&jw);
            free(eps.items);
            return sb_buf_detach(&b, NULL);
        }
    }
    free(eps.items);
    return NULL;
}

static const char *extract_like_status(const sb_json_t *node) {
    const sb_json_t *lbr = first_node(node, "likeButtonRenderer");
    if (lbr) {
        const char *v = jstr(lbr, "likeStatus");
        if (strcmp(v, "LIKE") == 0 || strcmp(v, "DISLIKE") == 0 || strcmp(v, "INDIFFERENT") == 0) {
            return v;
        }
    }
    const sb_json_t *ls = first_node(node, "likeStatus");
    if (ls && ls->type == SB_JSON_STR) {
        const char *v = ls->u.s.ptr;
        if (strcmp(v, "LIKE") == 0 || strcmp(v, "DISLIKE") == 0 || strcmp(v, "INDIFFERENT") == 0) {
            return v;
        }
    }
    return NULL;
}

static void continuation_of(const sb_json_t *obj, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!obj) return;
    const sb_json_t *ncd = first_node(obj, "nextContinuationData");
    const char *c = ncd ? jstr(ncd, "continuation") : "";
    if (*c) {
        sb_buf_append_str(out, c);
        return;
    }
    const sb_json_t *cc = first_node(obj, "continuationCommand");
    const char *t = cc ? jstr(cc, "token") : "";
    if (*t) {
        sb_buf_append_str(out, t);
    }
}

/* ---------- Parsed Item (Track or Browse Item) ---------- */

typedef struct {
    bool is_track;
    char *kind;
    char *video_id;
    char *browse_id;
    char *title;
    char *subtitle;
    ref_vec_t artists;
    bool has_album;
    sb_track_ref_t album;
    uint64_t duration;
    char *thumb;
    char *playlist_id;
    char *params;
    char *like_status;
    char *radio_json;
} parsed_item_t;

typedef struct {
    parsed_item_t *items;
    size_t len;
    size_t cap;
} item_vec_t;

static void parsed_item_free(parsed_item_t *it) {
    if (!it) return;
    free(it->kind);
    free(it->video_id);
    free(it->browse_id);
    free(it->title);
    free(it->subtitle);
    ref_vec_free(&it->artists);
    free(it->album.name);
    free(it->album.id);
    free(it->thumb);
    free(it->playlist_id);
    free(it->params);
    free(it->like_status);
    free(it->radio_json);
    memset(it, 0, sizeof(*it));
}

static void parsed_item_clone(const parsed_item_t *src, parsed_item_t *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->is_track = src->is_track;
    dst->kind = xstrdup(src->kind);
    dst->video_id = xstrdup(src->video_id);
    dst->browse_id = xstrdup(src->browse_id);
    dst->title = xstrdup(src->title);
    dst->subtitle = xstrdup(src->subtitle);
    ref_vec_clone(&src->artists, &dst->artists);
    dst->has_album = src->has_album;
    if (src->has_album) {
        dst->album.name = xstrdup(src->album.name);
        dst->album.id = xstrdup(src->album.id);
    }
    dst->duration = src->duration;
    dst->thumb = xstrdup(src->thumb);
    dst->playlist_id = xstrdup(src->playlist_id);
    dst->params = xstrdup(src->params);
    dst->like_status = xstrdup(src->like_status);
    dst->radio_json = xstrdup(src->radio_json);
}

static void item_vec_free(item_vec_t *v) {
    for (size_t i = 0; i < v->len; i++) parsed_item_free(&v->items[i]);
    free(v->items);
    memset(v, 0, sizeof(*v));
}

static void item_vec_push_take(item_vec_t *v, parsed_item_t *it) {
    if (v->len == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 16;
        parsed_item_t *p = realloc(v->items, nc * sizeof(*p));
        if (!p) { parsed_item_free(it); return; }
        v->items = p;
        v->cap = nc;
    }
    v->items[v->len++] = *it;
    memset(it, 0, sizeof(*it));
}

static void write_ref_vec(sb_jw_t *jw, const ref_vec_t *rv) {
    sb_jw_arr_begin(jw);
    for (size_t i = 0; i < rv->len; i++) {
        sb_jw_obj_begin(jw);
        sb_jw_kv_str(jw, "name", rv->items[i].name ? rv->items[i].name : "");
        sb_jw_kv_str(jw, "id", rv->items[i].id ? rv->items[i].id : "");
        sb_jw_obj_end(jw);
    }
    sb_jw_arr_end(jw);
}

static void write_parsed_item(sb_jw_t *jw, const parsed_item_t *it) {
    sb_jw_obj_begin(jw);
    sb_jw_kv_str(jw, "kind", it->kind ? it->kind : "");
    if (it->is_track) {
        sb_jw_kv_str(jw, "videoId", it->video_id ? it->video_id : "");
        sb_jw_kv_str(jw, "title", it->title ? it->title : "");
        sb_jw_key(jw, "artists");
        write_ref_vec(jw, &it->artists);
        if (it->has_album) {
            sb_jw_key(jw, "album");
            sb_jw_obj_begin(jw);
            sb_jw_kv_str(jw, "name", it->album.name ? it->album.name : "");
            sb_jw_kv_str(jw, "id", it->album.id ? it->album.id : "");
            sb_jw_obj_end(jw);
        } else {
            sb_jw_kv_null(jw, "album");
        }
        sb_jw_kv_u64(jw, "duration", it->duration);
        sb_jw_kv_str(jw, "thumb", it->thumb ? it->thumb : "");
        sb_jw_kv_str(jw, "playlistId", it->playlist_id ? it->playlist_id : "");
        sb_jw_kv_str(jw, "params", it->params ? it->params : "");
        if (it->radio_json && *it->radio_json) {
            sb_jw_key(jw, "radio");
            sb_jw_raw(jw, it->radio_json, strlen(it->radio_json));
        } else {
            sb_jw_kv_null(jw, "radio");
        }
        if (it->like_status && *it->like_status) {
            sb_jw_kv_str(jw, "likeStatus", it->like_status);
        }
    } else {
        sb_jw_kv_str(jw, "browseId", it->browse_id ? it->browse_id : "");
        sb_jw_kv_str(jw, "title", it->title ? it->title : "");
        sb_jw_kv_str(jw, "subtitle", it->subtitle ? it->subtitle : "");
        sb_jw_key(jw, "artists");
        write_ref_vec(jw, &it->artists);
        sb_jw_kv_str(jw, "thumb", it->thumb ? it->thumb : "");
        sb_jw_kv_str(jw, "playlistId", it->playlist_id ? it->playlist_id : "");
    }
    sb_jw_obj_end(jw);
}

static bool make_browse_item(const sb_json_t *be, const char *title, const run_list_t *sub,
                             const char *thumb, const sb_json_t *play_ep, parsed_item_t *out) {
    memset(out, 0, sizeof(*out));
    const char *bid = jstr(be, "browseId");
    if (!*bid) return false;
    const char *pt = page_kind(be);
    const char *kind = *pt ? pt : "playlist";

    sb_buf_t sub_str;
    sb_buf_init(&sub_str);
    join_segments(sub, &sub_str);

    out->is_track = false;
    out->kind = xstrdup(kind);
    out->browse_id = xstrdup(bid);
    out->title = xstrdup(title ? title : "");
    out->subtitle = sb_buf_detach(&sub_str, NULL);
    if (!out->subtitle) out->subtitle = xstrdup("");
    linked_refs(sub, "artist", &out->artists);
    out->thumb = xstrdup(thumb ? thumb : "");
    out->playlist_id = resolve_playlist_id(kind, bid, play_ep);
    return true;
}

static bool parse_list_item(const sb_json_t *r, uint32_t thumb_px, bool flat, parsed_item_t *out) {
    memset(out, 0, sizeof(*out));
    const sb_json_t *flex = jarr(r, "flexColumns");
    if (!flex || flex->u.arr.len == 0) return false;

    const sb_json_t *col0 = sb_json_ptr(flex->u.arr.items[0],
                                        "/musicResponsiveListItemFlexColumnRenderer/text");
    sb_buf_t title_buf;
    sb_buf_init(&title_buf);
    jtext(col0, &title_buf);
    if (title_buf.len == 0) {
        sb_buf_free(&title_buf);
        return false;
    }

    run_list_t rest = { 0 };
    for (size_t i = 1; i < flex->u.arr.len; i++) {
        const sb_json_t *ct = sb_json_ptr(flex->u.arr.items[i],
                                          "/musicResponsiveListItemFlexColumnRenderer/text");
        const sb_json_t *cruns = jarr(ct, "runs");
        if (!cruns || cruns->u.arr.len == 0) continue;
        if (rest.len > 0) run_list_push(&rest, &SEP_RUN_NODE);
        for (size_t j = 0; j < cruns->u.arr.len; j++) {
            run_list_push(&rest, cruns->u.arr.items[j]);
        }
    }

    sb_buf_t thumb_buf;
    sb_buf_init(&thumb_buf);
    best_thumb(thumbs_of(sb_json_obj_get(r, "thumbnail")), thumb_px, &thumb_buf);

    const sb_json_t *be = sb_json_ptr(r, "/navigationEndpoint/browseEndpoint");
    if (be) {
        const sb_json_t *pe = first_playlist_play(sb_json_obj_get(r, "overlay"));
        if (!pe) pe = first_playlist_play(sb_json_obj_get(r, "menu"));
        if (make_browse_item(be, title_buf.data, &rest,
                             thumb_buf.data ? thumb_buf.data : "", pe, out)) {
            sb_buf_free(&title_buf);
            sb_buf_free(&thumb_buf);
            run_list_free(&rest);
            return true;
        }
    }

    const sb_json_t *we = first_watch_endpoint(col0);
    if (!we) we = first_watch_endpoint(sb_json_obj_get(r, "overlay"));
    const char *vid = sb_json_str(sb_json_ptr(r, "/playlistItemData/videoId"), "");
    if (!*vid && we) vid = jstr(we, "videoId");
    if (!*vid) {
        sb_buf_free(&title_buf);
        sb_buf_free(&thumb_buf);
        run_list_free(&rest);
        return false;
    }

    out->is_track = true;
    out->kind = xstrdup(video_kind(we));
    out->video_id = xstrdup(vid);
    out->title = sb_buf_detach(&title_buf, NULL);
    linked_refs(&rest, "artist", &out->artists);

    uint64_t dur = 0;
    const sb_json_t *fixed = jarr(r, "fixedColumns");
    if (fixed) {
        sb_buf_t ftxt;
        sb_buf_init(&ftxt);
        for (size_t i = 0; i < fixed->u.arr.len && dur == 0; i++) {
            jtext(sb_json_ptr(fixed->u.arr.items[i],
                              "/musicResponsiveListItemFixedColumnRenderer/text"), &ftxt);
            if (ftxt.data) dur = sb_parse_seconds(ftxt.data);
        }
        sb_buf_free(&ftxt);
    }
    if (dur == 0) {
        str_vec_t segs;
        segment_texts(&rest, &segs);
        for (size_t i = 0; i < segs.len && dur == 0; i++) {
            dur = sb_parse_seconds(segs.items[i]);
        }
        str_vec_free(&segs);
    }

    if (out->artists.len == 0 && flex->u.arr.len > 1) {
        const sb_json_t *col1 = sb_json_ptr(flex->u.arr.items[1],
                                            "/musicResponsiveListItemFlexColumnRenderer/text");
        run_list_t c1_rl;
        run_list_from_arr(&c1_rl, jarr(col1, "runs"));
        str_vec_t line;
        segment_texts(&c1_rl, &line);
        size_t start = (flat && line.len > 1) ? 1 : 0;
        for (size_t i = start; i < line.len; i++) {
            bool has_digit = false;
            for (const char *c = line.items[i]; *c; c++) {
                if (isdigit((unsigned char)*c)) { has_digit = true; break; }
            }
            if (sb_parse_seconds(line.items[i]) == 0 && !has_digit) {
                ref_vec_push(&out->artists, line.items[i], "");
                break;
            }
        }
        str_vec_free(&line);
        run_list_free(&c1_rl);
    }

    out->has_album = first_album_ref(&rest, &out->album);
    out->duration = dur;
    out->thumb = thumb_buf.data ? sb_buf_detach(&thumb_buf, NULL) : xstrdup("");
    out->playlist_id = xstrdup(we ? jstr(we, "playlistId") : "");
    out->params = xstrdup(we ? jstr(we, "params") : "");
    out->radio_json = find_radio_ref_json(sb_json_obj_get(r, "menu"));

    run_list_free(&rest);
    return true;
}

static bool parse_two_row(const sb_json_t *r, uint32_t thumb_px, parsed_item_t *out) {
    memset(out, 0, sizeof(*out));
    sb_buf_t title_buf;
    sb_buf_init(&title_buf);
    jtext(sb_json_obj_get(r, "title"), &title_buf);
    if (title_buf.len == 0) {
        sb_buf_free(&title_buf);
        return false;
    }

    run_list_t sub;
    run_list_from_arr(&sub, jarr(sb_json_obj_get(r, "subtitle"), "runs"));
    sb_buf_t thumb_buf;
    sb_buf_init(&thumb_buf);
    best_thumb(thumbs_of(sb_json_obj_get(r, "thumbnailRenderer")), thumb_px, &thumb_buf);
    const sb_json_t *nav = sb_json_obj_get(r, "navigationEndpoint");

    const sb_json_t *be = sb_json_obj_get(nav, "browseEndpoint");
    if (be) {
        const sb_json_t *pe = first_playlist_play(sb_json_obj_get(r, "thumbnailOverlay"));
        if (!pe) pe = first_playlist_play(sb_json_obj_get(r, "menu"));
        if (make_browse_item(be, title_buf.data, &sub,
                             thumb_buf.data ? thumb_buf.data : "", pe, out)) {
            sb_buf_free(&title_buf);
            sb_buf_free(&thumb_buf);
            run_list_free(&sub);
            return true;
        }
    }

    const sb_json_t *we = sb_json_obj_get(nav, "watchEndpoint");
    if (!we) we = first_watch_endpoint(sb_json_obj_get(r, "thumbnailOverlay"));
    if (we && *jstr(we, "videoId")) {
        out->is_track = true;
        out->kind = xstrdup(video_kind(we));
        out->video_id = xstrdup(jstr(we, "videoId"));
        out->title = sb_buf_detach(&title_buf, NULL);
        fallback_first_artist(&sub, &out->artists);
        out->has_album = first_album_ref(&sub, &out->album);
        out->duration = 0;
        out->thumb = thumb_buf.data ? sb_buf_detach(&thumb_buf, NULL) : xstrdup("");
        out->playlist_id = xstrdup(jstr(we, "playlistId"));
        out->params = xstrdup(jstr(we, "params"));
        run_list_free(&sub);
        return true;
    }

    const sb_json_t *wpe = sb_json_obj_get(nav, "watchPlaylistEndpoint");
    if (wpe && *jstr(wpe, "playlistId")) {
        const char *pl = jstr(wpe, "playlistId");
        sb_buf_t sub_str, bid;
        sb_buf_init(&sub_str);
        sb_buf_init(&bid);
        join_segments(&sub, &sub_str);
        sb_buf_appendf(&bid, "VL%s", pl);
        out->is_track = false;
        out->kind = xstrdup("playlist");
        out->browse_id = sb_buf_detach(&bid, NULL);
        out->title = sb_buf_detach(&title_buf, NULL);
        out->subtitle = sub_str.data ? sb_buf_detach(&sub_str, NULL) : xstrdup("");
        out->thumb = thumb_buf.data ? sb_buf_detach(&thumb_buf, NULL) : xstrdup("");
        out->playlist_id = xstrdup(pl);
        run_list_free(&sub);
        return true;
    }

    sb_buf_free(&title_buf);
    sb_buf_free(&thumb_buf);
    run_list_free(&sub);
    return false;
}

static bool parse_panel_video(const sb_json_t *raw, uint32_t thumb_px, parsed_item_t *out) {
    memset(out, 0, sizeof(*out));
    const sb_json_t *r = sb_json_obj_get(raw, "playlistPanelVideoRenderer");
    if (!r) r = sb_json_ptr(raw, "/playlistPanelVideoWrapperRenderer/primaryRenderer/playlistPanelVideoRenderer");
    if (!r && sb_json_obj_get(raw, "videoId")) r = raw;
    if (!r) return false;

    const char *vid = jstr(r, "videoId");
    if (!*vid) return false;

    const sb_json_t *long_by = jarr(sb_json_obj_get(r, "longBylineText"), "runs");
    const sb_json_t *by_arr = (long_by && long_by->u.arr.len > 0)
                                  ? long_by
                                  : jarr(sb_json_obj_get(r, "shortBylineText"), "runs");
    run_list_t by;
    run_list_from_arr(&by, by_arr);

    sb_buf_t title_buf, len_buf, thumb_buf;
    sb_buf_init(&title_buf);
    sb_buf_init(&len_buf);
    sb_buf_init(&thumb_buf);
    jtext(sb_json_obj_get(r, "title"), &title_buf);
    jtext(sb_json_obj_get(r, "lengthText"), &len_buf);
    best_thumb(thumbs_of(sb_json_obj_get(r, "thumbnail")), thumb_px, &thumb_buf);

    const sb_json_t *we = sb_json_ptr(r, "/navigationEndpoint/watchEndpoint");
    out->is_track = true;
    out->kind = xstrdup(video_kind(we));
    out->video_id = xstrdup(vid);
    out->title = title_buf.data ? sb_buf_detach(&title_buf, NULL) : xstrdup("");
    fallback_first_artist(&by, &out->artists);
    out->has_album = first_album_ref(&by, &out->album);
    out->duration = len_buf.data ? sb_parse_seconds(len_buf.data) : 0;
    out->thumb = thumb_buf.data ? sb_buf_detach(&thumb_buf, NULL) : xstrdup("");
    out->playlist_id = xstrdup(we ? jstr(we, "playlistId") : "");
    out->params = xstrdup(we ? jstr(we, "params") : "");
    const char *ls = extract_like_status(r);
    if (ls) out->like_status = xstrdup(ls);

    sb_buf_free(&len_buf);
    run_list_free(&by);
    return true;
}

static void parse_items_vec(const sb_json_t *raw_list, uint32_t thumb_px, bool flat, item_vec_t *out) {
    memset(out, 0, sizeof(*out));
    if (!raw_list || raw_list->type != SB_JSON_ARR) return;
    for (size_t i = 0; i < raw_list->u.arr.len; i++) {
        const sb_json_t *row = raw_list->u.arr.items[i];
        parsed_item_t it;
        bool ok = false;
        const sb_json_t *r = sb_json_obj_get(row, "musicResponsiveListItemRenderer");
        if (r) {
            ok = parse_list_item(r, thumb_px, flat, &it);
        } else if ((r = sb_json_obj_get(row, "musicTwoRowItemRenderer")) != NULL) {
            ok = parse_two_row(r, thumb_px, &it);
        } else if (sb_json_obj_get(row, "playlistPanelVideoRenderer") ||
                   sb_json_obj_get(row, "playlistPanelVideoWrapperRenderer")) {
            ok = parse_panel_video(row, thumb_px, &it);
        }
        if (ok) item_vec_push_take(out, &it);
    }
}

static void parsed_item_to_track(const parsed_item_t *it, sb_track_t *t) {
    sb_track_init(t);
    free(t->kind);
    t->kind = xstrdup(it->kind ? it->kind : "song");
    t->video_id = xstrdup(it->video_id ? it->video_id : "");
    t->title = xstrdup(it->title ? it->title : "");
    for (size_t i = 0; i < it->artists.len; i++) {
        sb_track_add_artist(t, it->artists.items[i].name, it->artists.items[i].id);
    }
    if (it->has_album) {
        t->has_album = true;
        t->album.name = xstrdup(it->album.name ? it->album.name : "");
        t->album.id = xstrdup(it->album.id ? it->album.id : "");
    }
    t->duration = (double)it->duration;
    t->thumb = xstrdup(it->thumb ? it->thumb : "");
    t->playlist_id = xstrdup(it->playlist_id ? it->playlist_id : "");
    t->params = xstrdup(it->params ? it->params : "");
    if (it->like_status) t->like_status = xstrdup(it->like_status);
    if (it->radio_json) t->radio_json = xstrdup(it->radio_json);
}

static void parse_tracks_list(const sb_json_t *raw_list, uint32_t thumb_px, sb_track_list_t *out) {
    sb_track_list_init(out);
    item_vec_t iv;
    parse_items_vec(raw_list, thumb_px, false, &iv);
    for (size_t i = 0; i < iv.len; i++) {
        if (iv.items[i].is_track && iv.items[i].video_id && *iv.items[i].video_id) {
            sb_track_t tr;
            parsed_item_to_track(&iv.items[i], &tr);
            sb_track_list_push_take(out, &tr);
        }
    }
    item_vec_free(&iv);
}

/* ---------- Search ---------- */

static bool parse_top_card(const sb_json_t *card, parsed_item_t *out) {
    memset(out, 0, sizeof(*out));
    run_list_t sub;
    run_list_from_arr(&sub, jarr(sb_json_obj_get(card, "subtitle"), "runs"));
    sb_buf_t title_buf, thumb_buf;
    sb_buf_init(&title_buf);
    sb_buf_init(&thumb_buf);
    jtext(sb_json_obj_get(card, "title"), &title_buf);
    best_thumb(thumbs_of(sb_json_obj_get(card, "thumbnail")), 240, &thumb_buf);

    const sb_json_t *nav = sb_json_obj_get(card, "onTap");
    if (!nav) nav = sb_json_ptr(card, "/title/runs/0/navigationEndpoint");

    const sb_json_t *be = sb_json_obj_get(nav, "browseEndpoint");
    if (be && make_browse_item(be, title_buf.data ? title_buf.data : "", &sub,
                               thumb_buf.data ? thumb_buf.data : "",
                               first_playlist_play(sb_json_obj_get(card, "buttons")), out)) {
        sb_buf_free(&title_buf);
        sb_buf_free(&thumb_buf);
        run_list_free(&sub);
        return true;
    }

    const sb_json_t *we = sb_json_obj_get(nav, "watchEndpoint");
    if (!we) we = first_watch_endpoint(sb_json_obj_get(card, "buttons"));
    if (we && *jstr(we, "videoId")) {
        out->is_track = true;
        out->kind = xstrdup(video_kind(we));
        out->video_id = xstrdup(jstr(we, "videoId"));
        out->title = title_buf.data ? sb_buf_detach(&title_buf, NULL) : xstrdup("");
        linked_refs(&sub, "artist", &out->artists);
        out->has_album = first_album_ref(&sub, &out->album);
        out->duration = 0;
        out->thumb = thumb_buf.data ? sb_buf_detach(&thumb_buf, NULL) : xstrdup("");
        out->playlist_id = xstrdup(jstr(we, "playlistId"));
        out->params = xstrdup(jstr(we, "params"));
        run_list_free(&sub);
        return true;
    }

    sb_buf_free(&title_buf);
    sb_buf_free(&thumb_buf);
    run_list_free(&sub);
    return false;
}

bool sb_parse_search(const sb_json_t *data, bool has_filter, sb_buf_t *out_json) {
    bool has_top = false;
    parsed_item_t top;
    memset(&top, 0, sizeof(top));

    item_vec_t songs = { 0 }, videos = { 0 }, albums = { 0 }, artists = { 0 }, playlists = { 0 }, all = { 0 };
    str_vec_t seen = { 0 };
    sb_buf_t cont;
    sb_buf_init(&cont);

    node_vec_t cards;
    collect_nodes(data, "musicCardShelfRenderer", &cards);
    for (size_t i = 0; i < cards.len; i++) {
        parsed_item_t maybe_top;
        bool has_mt = parse_top_card(cards.items[i], &maybe_top);
        if (!has_top && has_mt) {
            parsed_item_clone(&maybe_top, &top);
            has_top = true;
        }
        item_vec_t citems;
        parse_items_vec(jarr(cards.items[i], "contents"), 120, true, &citems);
        for (size_t j = 0; j < citems.len; j++) {
            parsed_item_t *it = &citems.items[j];
            if (has_mt && maybe_top.kind && strcmp(maybe_top.kind, "artist") == 0 &&
                it->is_track && it->video_id && *it->video_id && it->artists.len == 0) {
                ref_vec_push(&it->artists, maybe_top.title, maybe_top.browse_id);
            }
            const char *id = (it->is_track && it->video_id && *it->video_id) ? it->video_id : (it->browse_id ? it->browse_id : "");
            char dkey[256];
            int dn = snprintf(dkey, sizeof(dkey), "%s:%s", it->kind ? it->kind : "", id);
            if (dn > 0 && !str_vec_contains(&seen, dkey)) {
                str_vec_push(&seen, dkey, strlen(dkey));
                parsed_item_t copy;
                parsed_item_clone(it, &copy);
                item_vec_push_take(&all, &copy);
                const char *k = it->kind ? it->kind : "";
                if (strcmp(k, "song") == 0 || strcmp(k, "episode") == 0) item_vec_push_take(&songs, it);
                else if (strcmp(k, "video") == 0) item_vec_push_take(&videos, it);
                else if (strcmp(k, "album") == 0) item_vec_push_take(&albums, it);
                else if (strcmp(k, "artist") == 0) item_vec_push_take(&artists, it);
                else if (strcmp(k, "playlist") == 0 || strcmp(k, "podcast") == 0) item_vec_push_take(&playlists, it);
            }
        }
        item_vec_free(&citems);
        if (has_mt) parsed_item_free(&maybe_top);
    }
    free(cards.items);

    node_vec_t shelves;
    collect_nodes(data, "musicShelfRenderer", &shelves);
    for (size_t i = 0; i < shelves.len; i++) {
        item_vec_t sitems;
        parse_items_vec(jarr(shelves.items[i], "contents"), 120, !has_filter, &sitems);
        for (size_t j = 0; j < sitems.len; j++) {
            parsed_item_t *it = &sitems.items[j];
            const char *id = (it->is_track && it->video_id && *it->video_id) ? it->video_id : (it->browse_id ? it->browse_id : "");
            char dkey[256];
            int dn = snprintf(dkey, sizeof(dkey), "%s:%s", it->kind ? it->kind : "", id);
            if (dn > 0 && !str_vec_contains(&seen, dkey)) {
                str_vec_push(&seen, dkey, strlen(dkey));
                parsed_item_t copy;
                parsed_item_clone(it, &copy);
                item_vec_push_take(&all, &copy);
                const char *k = it->kind ? it->kind : "";
                if (strcmp(k, "song") == 0 || strcmp(k, "episode") == 0) item_vec_push_take(&songs, it);
                else if (strcmp(k, "video") == 0) item_vec_push_take(&videos, it);
                else if (strcmp(k, "album") == 0) item_vec_push_take(&albums, it);
                else if (strcmp(k, "artist") == 0) item_vec_push_take(&artists, it);
                else if (strcmp(k, "playlist") == 0 || strcmp(k, "podcast") == 0) item_vec_push_take(&playlists, it);
            }
        }
        item_vec_free(&sitems);
        if (cont.len == 0) continuation_of(shelves.items[i], &cont);
    }
    free(shelves.items);
    if (cont.len == 0) continuation_of(data, &cont);

    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);
    sb_jw_obj_begin(&jw);
    if (has_top) {
        sb_jw_key(&jw, "top");
        write_parsed_item(&jw, &top);
    } else {
        sb_jw_kv_null(&jw, "top");
    }

    const char *names[6] = { "songs", "videos", "albums", "artists", "playlists", "all" };
    item_vec_t *vecs[6] = { &songs, &videos, &albums, &artists, &playlists, &all };
    for (int k = 0; k < 6; k++) {
        sb_jw_key(&jw, names[k]);
        sb_jw_arr_begin(&jw);
        for (size_t i = 0; i < vecs[k]->len; i++) {
            write_parsed_item(&jw, &vecs[k]->items[i]);
        }
        sb_jw_arr_end(&jw);
    }
    sb_jw_kv_str(&jw, "continuation", cont.data ? cont.data : "");
    sb_jw_obj_end(&jw);

    if (has_top) parsed_item_free(&top);
    item_vec_free(&songs); item_vec_free(&videos); item_vec_free(&albums);
    item_vec_free(&artists); item_vec_free(&playlists); item_vec_free(&all);
    str_vec_free(&seen);
    sb_buf_free(&cont);
    return !jw.failed;
}

bool sb_parse_suggestions(const sb_json_t *data, sb_buf_t *out_json) {
    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);
    sb_jw_arr_begin(&jw);

    str_vec_t seen = { 0 };
    node_vec_t items;
    collect_nodes(data, "searchSuggestionRenderer", &items);
    sb_buf_t q;
    sb_buf_init(&q);
    for (size_t i = 0; i < items.len; i++) {
        jtext(sb_json_obj_get(items.items[i], "suggestion"), &q);
        if (q.len == 0) {
            const char *s = sb_json_str(sb_json_ptr(items.items[i], "/navigationEndpoint/searchEndpoint/query"), "");
            sb_buf_append_str(&q, s);
        }
        if (q.len > 0 && !str_vec_contains(&seen, q.data)) {
            str_vec_push(&seen, q.data, q.len);
            sb_jw_strn(&jw, q.data, q.len);
        }
    }
    sb_jw_arr_end(&jw);
    sb_buf_free(&q);
    free(items.items);
    str_vec_free(&seen);
    return !jw.failed;
}

/* ---------- Browse (Album, Playlist, Artist, Page, Grid) ---------- */

static const sb_json_t *responsive_header(const sb_json_t *data) {
    const sb_json_t *h = first_node(data, "musicResponsiveHeaderRenderer");
    if (!h) {
        const sb_json_t *ed = first_node(data, "musicEditablePlaylistDetailHeaderRenderer");
        if (ed) h = sb_json_ptr(ed, "/header/musicResponsiveHeaderRenderer");
    }
    if (!h) h = first_node(data, "musicDetailHeaderRenderer");
    return h;
}

static char *more_endpoint_json(const sb_json_t *obj) {
    const sb_json_t *be = sb_json_ptr(obj, "/moreContentButton/buttonRenderer/navigationEndpoint/browseEndpoint");
    if (!be) be = sb_json_ptr(obj, "/bottomEndpoint/browseEndpoint");
    if (!be) be = sb_json_ptr(obj, "/header/musicCarouselShelfBasicHeaderRenderer/moreContentButton/buttonRenderer/navigationEndpoint/browseEndpoint");
    if (!be) return NULL;
    const char *bid = jstr(be, "browseId");
    if (!*bid) return NULL;
    sb_buf_t b;
    sb_buf_init(&b);
    sb_jw_t jw;
    sb_jw_init(&jw, &b, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "browseId", bid);
    sb_jw_kv_str(&jw, "params", jstr(be, "params"));
    sb_jw_obj_end(&jw);
    return sb_buf_detach(&b, NULL);
}

static void write_sections(sb_jw_t *jw, const sb_json_t *data, uint32_t thumb_px) {
    const sb_json_t *list = first_node(data, "sectionListRenderer");
    if (!list) list = sb_json_ptr(data, "/continuationContents/sectionListContinuation");
    const sb_json_t *contents = jarr(list, "contents");

    sb_jw_arr_begin(jw);
    if (contents) {
        sb_buf_t title;
        sb_buf_init(&title);
        for (size_t i = 0; i < contents->u.arr.len; i++) {
            const sb_json_t *c = contents->u.arr.items[i];
            const sb_json_t *raw = NULL;
            char *more = NULL;
            sb_buf_clear(&title);

            const sb_json_t *sh = sb_json_obj_get(c, "musicCarouselShelfRenderer");
            if (sh) {
                jtext(sb_json_ptr(sh, "/header/musicCarouselShelfBasicHeaderRenderer/title"), &title);
                raw = jarr(sh, "contents");
                more = more_endpoint_json(sh);
            } else if ((sh = sb_json_obj_get(c, "musicShelfRenderer")) != NULL) {
                jtext(sb_json_obj_get(sh, "title"), &title);
                raw = jarr(sh, "contents");
                more = more_endpoint_json(sh);
            } else if ((sh = sb_json_obj_get(c, "gridRenderer")) != NULL) {
                jtext(sb_json_ptr(sh, "/header/gridHeaderRenderer/title"), &title);
                raw = jarr(sh, "items");
            } else {
                continue;
            }

            item_vec_t rows;
            parse_items_vec(raw, thumb_px, false, &rows);
            if (rows.len > 0) {
                sb_jw_obj_begin(jw);
                sb_jw_kv_str(jw, "title", title.data ? title.data : "");
                sb_jw_key(jw, "items");
                sb_jw_arr_begin(jw);
                for (size_t j = 0; j < rows.len; j++) write_parsed_item(jw, &rows.items[j]);
                sb_jw_arr_end(jw);
                if (more) {
                    sb_jw_key(jw, "more");
                    sb_jw_raw(jw, more, strlen(more));
                } else {
                    sb_jw_kv_null(jw, "more");
                }
                sb_jw_obj_end(jw);
            }
            item_vec_free(&rows);
            free(more);
        }
        sb_buf_free(&title);
    }
    sb_jw_arr_end(jw);
}

static bool parse_album(const sb_json_t *data, sb_buf_t *out_json) {
    const sb_json_t *h = responsive_header(data);
    run_list_t strap;
    run_list_from_arr(&strap, jarr(sb_json_obj_get(h, "straplineTextOne"), "runs"));
    ref_vec_t artists;
    linked_refs(&strap, "artist", &artists);
    if (artists.len == 0 && strap.len > 0) {
        sb_buf_t st;
        sb_buf_init(&st);
        jtext(sb_json_obj_get(h, "straplineTextOne"), &st);
        if (st.len > 0) ref_vec_push(&artists, st.data, "");
        sb_buf_free(&st);
    }
    run_list_free(&strap);

    const sb_json_t *play = first_playlist_play(sb_json_obj_get(h, "buttons"));
    sb_buf_t thumb, thumb120, title, sub;
    sb_buf_init(&thumb); sb_buf_init(&thumb120); sb_buf_init(&title); sb_buf_init(&sub);
    best_thumb(thumbs_of(sb_json_obj_get(h, "thumbnail")), 544, &thumb);
    sb_parse_sized_image(thumb.data ? thumb.data : "", 120, &thumb120);
    jtext(sb_json_obj_get(h, "title"), &title);
    run_list_t sub_rl;
    run_list_from_arr(&sub_rl, jarr(sb_json_obj_get(h, "subtitle"), "runs"));
    join_segments(&sub_rl, &sub);
    run_list_free(&sub_rl);

    const sb_json_t *shelf = first_node(data, "musicShelfRenderer");
    if (!shelf) shelf = first_node(data, "musicPlaylistShelfRenderer");
    item_vec_t tracks;
    parse_items_vec(jarr(shelf, "contents"), 120, false, &tracks);

    for (size_t i = 0; i < tracks.len; i++) {
        parsed_item_t *t = &tracks.items[i];
        if (t->artists.len == 0) ref_vec_clone(&artists, &t->artists);
        if (!t->thumb || !*t->thumb) {
            free(t->thumb);
            t->thumb = xstrdup(thumb120.data ? thumb120.data : "");
        }
        if (!t->has_album) {
            t->has_album = true;
            t->album.name = xstrdup(title.data ? title.data : "");
            t->album.id = xstrdup("");
        }
    }

    const char *pl = play ? jstr(play, "playlistId") : "";
    const char *playlist_id = (*pl && !is_radio_id(pl)) ? pl : "";
    if (!*playlist_id) {
        for (size_t i = 0; i < tracks.len; i++) {
            const char *tpl = tracks.items[i].playlist_id;
            if (tpl && *tpl && !is_radio_id(tpl)) { playlist_id = tpl; break; }
        }
    }
    if (!*playlist_id && *pl) playlist_id = pl;

    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "kind", "album");
    sb_jw_kv_str(&jw, "title", title.data ? title.data : "");
    sb_jw_kv_str(&jw, "subtitle", sub.data ? sub.data : "");
    sb_jw_key(&jw, "artists");
    write_ref_vec(&jw, &artists);
    sb_jw_kv_str(&jw, "thumb", thumb.data ? thumb.data : "");
    sb_jw_kv_str(&jw, "playlistId", playlist_id);
    sb_jw_key(&jw, "tracks");
    sb_jw_arr_begin(&jw);
    for (size_t i = 0; i < tracks.len; i++) write_parsed_item(&jw, &tracks.items[i]);
    sb_jw_arr_end(&jw);
    sb_jw_obj_end(&jw);

    item_vec_free(&tracks);
    ref_vec_free(&artists);
    sb_buf_free(&thumb); sb_buf_free(&thumb120); sb_buf_free(&title); sb_buf_free(&sub);
    return !jw.failed;
}

static bool parse_playlist(const sb_json_t *data, const char *browse_id, sb_buf_t *out_json) {
    const sb_json_t *h = responsive_header(data);
    const sb_json_t *shelf = first_node(data, "musicPlaylistShelfRenderer");
    if (!shelf) shelf = first_node(data, "musicShelfRenderer");
    const sb_json_t *raw = shelf ? jarr(shelf, "contents") : NULL;
    if (!raw) {
        raw = first_node(data, "continuationItems");
        if (!raw) raw = sb_json_ptr(data, "/continuationContents/musicPlaylistShelfContinuation/contents");
        if (raw && raw->type != SB_JSON_ARR) raw = NULL;
    }

    item_vec_t tracks;
    parse_items_vec(raw, 120, false, &tracks);
    const sb_json_t *play = first_playlist_play(sb_json_obj_get(h, "buttons"));
    char *radio = find_radio_ref_json(sb_json_obj_get(h, "buttons"));

    const char *pl_play = play ? jstr(play, "playlistId") : "";
    const char *pl_shelf = shelf ? jstr(shelf, "playlistId") : "";
    const char *playlist_id = (*pl_play && !is_radio_id(pl_play)) ? pl_play : "";
    if (!*playlist_id && *pl_shelf && !is_radio_id(pl_shelf)) playlist_id = pl_shelf;
    if (!*playlist_id) {
        for (size_t i = 0; i < tracks.len; i++) {
            const char *tpl = tracks.items[i].playlist_id;
            if (tpl && *tpl && !is_radio_id(tpl)) { playlist_id = tpl; break; }
        }
    }
    if (!*playlist_id && browse_id && strncmp(browse_id, "VL", 2) == 0) playlist_id = browse_id + 2;
    if (!*playlist_id && *pl_play) playlist_id = pl_play;

    if (*playlist_id && !is_radio_id(playlist_id)) {
        for (size_t i = 0; i < tracks.len; i++) {
            const char *cur = tracks.items[i].playlist_id;
            if (!cur || !*cur || is_radio_id(cur)) {
                free(tracks.items[i].playlist_id);
                tracks.items[i].playlist_id = xstrdup(playlist_id);
            }
        }
    }

    sb_buf_t title, sub, author, thumb, cont;
    sb_buf_init(&title); sb_buf_init(&sub); sb_buf_init(&author); sb_buf_init(&thumb); sb_buf_init(&cont);
    jtext(sb_json_obj_get(h, "title"), &title);
    const sb_json_t *sub_node = sb_json_obj_get(h, "secondSubtitle");
    if (!sub_node) sub_node = sb_json_obj_get(h, "subtitle");
    run_list_t sub_rl;
    run_list_from_arr(&sub_rl, jarr(sub_node, "runs"));
    join_segments(&sub_rl, &sub);
    run_list_free(&sub_rl);

    jtext(sb_json_obj_get(h, "straplineTextOne"), &author);
    if (author.len == 0) {
        const char *fp = sb_json_str(sb_json_ptr(h, "/facepile/avatarStackViewModel/text/content"), "");
        sb_buf_append_str(&author, fp);
    }
    best_thumb(thumbs_of(sb_json_obj_get(h, "thumbnail")), 544, &thumb);
    continuation_of(shelf ? shelf : data, &cont);

    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "kind", "playlist");
    sb_jw_kv_str(&jw, "title", title.data ? title.data : "");
    sb_jw_kv_str(&jw, "subtitle", sub.data ? sub.data : "");
    sb_jw_kv_str(&jw, "author", author.data ? author.data : "");
    sb_jw_kv_str(&jw, "thumb", thumb.data ? thumb.data : "");
    sb_jw_kv_str(&jw, "playlistId", playlist_id);
    if (radio) {
        sb_jw_key(&jw, "radio");
        sb_jw_raw(&jw, radio, strlen(radio));
    } else {
        sb_jw_kv_null(&jw, "radio");
    }
    sb_jw_key(&jw, "tracks");
    sb_jw_arr_begin(&jw);
    for (size_t i = 0; i < tracks.len; i++) write_parsed_item(&jw, &tracks.items[i]);
    sb_jw_arr_end(&jw);
    sb_jw_kv_str(&jw, "continuation", cont.data ? cont.data : "");
    sb_jw_obj_end(&jw);

    free(radio);
    item_vec_free(&tracks);
    sb_buf_free(&title); sb_buf_free(&sub); sb_buf_free(&author); sb_buf_free(&thumb); sb_buf_free(&cont);
    return !jw.failed;
}

static bool parse_artist(const sb_json_t *data, sb_buf_t *out_json) {
    const sb_json_t *h = first_node(data, "musicImmersiveHeaderRenderer");
    if (!h) h = first_node(data, "musicVisualHeaderRenderer");
    if (!h) h = responsive_header(data);

    char *shuffle = endpoint_ref_json(sb_json_ptr(h, "/playButton/buttonRenderer/navigationEndpoint/watchEndpoint"));
    const sb_json_t *radio_ep = sb_json_ptr(h, "/startRadioButton/buttonRenderer/navigationEndpoint/watchEndpoint");
    if (!radio_ep) radio_ep = sb_json_ptr(h, "/startRadioButton/buttonRenderer/navigationEndpoint/watchPlaylistEndpoint");
    char *radio = endpoint_ref_json(radio_ep);

    sb_buf_t title, sub, thumb;
    sb_buf_init(&title); sb_buf_init(&sub); sb_buf_init(&thumb);
    jtext(sb_json_obj_get(h, "title"), &title);
    jtext(sb_json_obj_get(h, "monthlyListenerCount"), &sub);
    if (sub.len == 0) {
        jtext(sb_json_ptr(h, "/subscriptionButton/subscribeButtonRenderer/subscriberCountText"), &sub);
    }
    best_thumb(thumbs_of(sb_json_obj_get(h, "thumbnail")), 544, &thumb);

    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "kind", "artist");
    sb_jw_kv_str(&jw, "title", title.data ? title.data : "");
    sb_jw_kv_str(&jw, "subtitle", sub.data ? sub.data : "");
    sb_jw_kv_str(&jw, "thumb", thumb.data ? thumb.data : "");
    if (shuffle) { sb_jw_key(&jw, "shuffle"); sb_jw_raw(&jw, shuffle, strlen(shuffle)); }
    else sb_jw_kv_null(&jw, "shuffle");
    if (radio) { sb_jw_key(&jw, "radio"); sb_jw_raw(&jw, radio, strlen(radio)); }
    else sb_jw_kv_null(&jw, "radio");
    sb_jw_key(&jw, "sections");
    write_sections(&jw, data, 240);
    sb_jw_obj_end(&jw);

    free(shuffle); free(radio);
    sb_buf_free(&title); sb_buf_free(&sub); sb_buf_free(&thumb);
    return !jw.failed;
}

bool sb_parse_browse(const char *browse_id, const sb_json_t *data, sb_buf_t *out_json) {
    if (browse_id && strncmp(browse_id, "MPRE", 4) == 0) return parse_album(data, out_json);
    if (browse_id && (strncmp(browse_id, "UC", 2) == 0 || strncmp(browse_id, "MPLA", 4) == 0)) {
        return parse_artist(data, out_json);
    }
    if (browse_id && strncmp(browse_id, "VL", 2) == 0) return parse_playlist(data, browse_id, out_json);

    const sb_json_t *h = responsive_header(data);
    sb_buf_t title;
    sb_buf_init(&title);
    if (h) jtext(sb_json_obj_get(h, "title"), &title);

    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "kind", "page");
    sb_jw_kv_str(&jw, "title", title.data ? title.data : "");
    sb_jw_key(&jw, "sections");
    write_sections(&jw, data, 240);
    sb_jw_obj_end(&jw);
    sb_buf_free(&title);
    return !jw.failed;
}

bool sb_parse_grid_token(const sb_json_t *data, sb_buf_t *out_token) {
    sb_buf_clear(out_token);
    node_vec_t grids;
    collect_nodes(data, "gridRenderer", &grids);
    for (size_t i = 0; i < grids.len; i++) {
        continuation_of(grids.items[i], out_token);
        if (out_token->len > 0) break;
    }
    free(grids.items);
    if (out_token->len == 0) continuation_of(data, out_token);
    return out_token->len > 0;
}

bool sb_parse_grid_page(const sb_json_t *data, uint32_t thumb_px,
                        sb_buf_t *out_items_json, sb_buf_t *out_cont) {
    const sb_json_t *g = sb_json_ptr(data, "/continuationContents/gridContinuation");
    if (!g) g = sb_json_ptr(data, "/continuationContents/sectionListContinuation");
    const sb_json_t *raw = g ? jarr(g, "contents") : NULL;
    if (!raw && g) raw = jarr(g, "items");

    sb_buf_clear(out_cont);
    if (g) continuation_of(g, out_cont);
    if (out_cont->len == 0) continuation_of(data, out_cont);

    item_vec_t rows;
    parse_items_vec(raw, thumb_px, false, &rows);
    sb_buf_clear(out_items_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_items_json, false);
    sb_jw_arr_begin(&jw);
    for (size_t i = 0; i < rows.len; i++) write_parsed_item(&jw, &rows.items[i]);
    sb_jw_arr_end(&jw);
    item_vec_free(&rows);
    return !jw.failed;
}

/* ---------- Watch / Queue ---------- */

void sb_watch_info_free(sb_watch_info_t *w) {
    if (!w) return;
    free(w->lyrics_id);
    free(w->like_status);
    sb_track_list_free(&w->queue);
    free(w->continuation);
    memset(w, 0, sizeof(*w));
}

void sb_parse_watch_info(const sb_json_t *data, sb_watch_info_t *out) {
    memset(out, 0, sizeof(*out));
    const char *lyrics_id = "";
    node_vec_t tabs;
    collect_nodes(data, "tabRenderer", &tabs);
    for (size_t i = 0; i < tabs.len; i++) {
        bool unsel = false;
        if (sb_json_as_bool(sb_json_obj_get(tabs.items[i], "unselectable"), &unsel) && unsel) {
            continue;
        }
        const char *bid = sb_json_str(sb_json_ptr(tabs.items[i], "/endpoint/browseEndpoint/browseId"), "");
        if (strncmp(bid, "MPLYt", 5) == 0) {
            lyrics_id = bid;
            break;
        }
    }
    free(tabs.items);

    out->lyrics_id = xstrdup(lyrics_id);
    const char *ls = extract_like_status(data);
    out->like_status = xstrdup(ls ? ls : "");

    const sb_json_t *panel = first_node(data, "playlistPanelRenderer");
    parse_tracks_list(jarr(panel, "contents"), 120, &out->queue);
    sb_buf_t cont;
    sb_buf_init(&cont);
    continuation_of(panel, &cont);
    out->continuation = cont.data ? sb_buf_detach(&cont, NULL) : xstrdup("");
}

void sb_parse_queue_page(const sb_json_t *data, sb_track_list_t *out_tracks, sb_buf_t *out_cont) {
    const sb_json_t *c = sb_json_ptr(data, "/continuationContents/playlistPanelContinuation");
    parse_tracks_list(jarr(c, "contents"), 120, out_tracks);
    continuation_of(c, out_cont);
}

void sb_parse_queue_entries(const sb_json_t *data, sb_track_list_t *out_tracks) {
    sb_track_list_init(out_tracks);
    const sb_json_t *qds = jarr(data, "queueDatas");
    if (!qds) return;
    for (size_t i = 0; i < qds->u.arr.len; i++) {
        const sb_json_t *content = sb_json_obj_get(qds->u.arr.items[i], "content");
        if (!content) continue;
        parsed_item_t it;
        bool ok = false;
        const sb_json_t *r = sb_json_obj_get(content, "musicResponsiveListItemRenderer");
        if (r) ok = parse_list_item(r, 120, false, &it);
        else if ((r = sb_json_obj_get(content, "musicTwoRowItemRenderer")) != NULL) ok = parse_two_row(r, 120, &it);
        else if (sb_json_obj_get(content, "playlistPanelVideoRenderer") ||
                 sb_json_obj_get(content, "playlistPanelVideoWrapperRenderer")) {
            ok = parse_panel_video(content, 120, &it);
        }
        if (ok) {
            if (it.is_track && it.video_id && *it.video_id) {
                sb_track_t tr;
                parsed_item_to_track(&it, &tr);
                sb_track_list_push_take(out_tracks, &tr);
            }
            parsed_item_free(&it);
        }
    }
}

/* ---------- Lyrics ---------- */

typedef struct {
    uint64_t t;
    uint64_t end;
    const char *text;
} lyric_line_t;

static int lyric_cmp(const void *a, const void *b) {
    const lyric_line_t *la = (const lyric_line_t *)a;
    const lyric_line_t *lb = (const lyric_line_t *)b;
    if (la->t < lb->t) return -1;
    if (la->t > lb->t) return 1;
    return 0;
}

static uint64_t parse_ms_field(const sb_json_t *row, const char *ptr) {
    const sb_json_t *v = sb_json_ptr(row, ptr);
    if (!v) return 0;
    uint64_t u = 0;
    if (sb_json_as_u64(v, &u)) return u;
    const char *s = NULL;
    if (sb_json_as_str(v, &s, NULL) && s && *s) return (uint64_t)strtoull(s, NULL, 10);
    return 0;
}

bool sb_parse_lyrics(const sb_json_t *timed_data, const sb_json_t *plain_data, sb_buf_t *out_json) {
    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);

    const sb_json_t *timed = timed_data ? first_node(timed_data, "timedLyricsData") : NULL;
    const sb_json_t *rows = timed ? jarr(timed, "timedLyricsData") : NULL;
    if (rows && rows->u.arr.len > 0) {
        lyric_line_t *lines = calloc(rows->u.arr.len, sizeof(*lines));
        if (lines) {
            for (size_t i = 0; i < rows->u.arr.len; i++) {
                const sb_json_t *row = rows->u.arr.items[i];
                lines[i].t = parse_ms_field(row, "/cueRange/startTimeMilliseconds");
                lines[i].end = parse_ms_field(row, "/cueRange/endTimeMilliseconds");
                lines[i].text = jstr(row, "lyricLine");
            }
            qsort(lines, rows->u.arr.len, sizeof(*lines), lyric_cmp);

            sb_jw_obj_begin(&jw);
            sb_jw_kv_str(&jw, "kind", "timed");
            sb_jw_key(&jw, "lines");
            sb_jw_arr_begin(&jw);
            for (size_t i = 0; i < rows->u.arr.len; i++) {
                sb_jw_obj_begin(&jw);
                sb_jw_kv_u64(&jw, "t", lines[i].t);
                sb_jw_kv_u64(&jw, "end", lines[i].end);
                sb_jw_kv_str(&jw, "text", lines[i].text);
                sb_jw_obj_end(&jw);
            }
            sb_jw_arr_end(&jw);
            sb_jw_kv_str(&jw, "text", "");
            sb_jw_kv_str(&jw, "source", jstr(timed, "sourceMessage"));
            sb_jw_obj_end(&jw);
            free(lines);
            return !jw.failed;
        }
    }

    const sb_json_t *plain = plain_data ? first_node(plain_data, "musicDescriptionShelfRenderer") : NULL;
    if (plain) {
        sb_buf_t body, src;
        sb_buf_init(&body); sb_buf_init(&src);
        jtext(sb_json_obj_get(plain, "description"), &body);
        if (body.len > 0) {
            jtext(sb_json_obj_get(plain, "footer"), &src);
            sb_jw_obj_begin(&jw);
            sb_jw_kv_str(&jw, "kind", "plain");
            sb_jw_key(&jw, "lines");
            sb_jw_arr_begin(&jw);
            sb_jw_arr_end(&jw);
            sb_jw_kv_str(&jw, "text", body.data);
            sb_jw_kv_str(&jw, "source", src.data ? src.data : "");
            sb_jw_obj_end(&jw);
            sb_buf_free(&body); sb_buf_free(&src);
            return !jw.failed;
        }
        sb_buf_free(&body); sb_buf_free(&src);
    }

    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "kind", "none");
    sb_jw_key(&jw, "lines");
    sb_jw_arr_begin(&jw);
    sb_jw_arr_end(&jw);
    sb_jw_kv_str(&jw, "text", "");
    sb_jw_kv_str(&jw, "source", "");
    sb_jw_obj_end(&jw);
    return !jw.failed;
}

/* ---------- Accounts & Playlists ---------- */

bool sb_parse_account_info(const sb_json_t *data, sb_buf_t *out_json) {
    const sb_json_t *header = first_node(data, "activeAccountHeaderRenderer");
    sb_buf_t name, email, avatar;
    sb_buf_init(&name); sb_buf_init(&email); sb_buf_init(&avatar);
    jtext(sb_json_obj_get(header, "accountName"), &name);
    jtext(sb_json_obj_get(header, "email"), &email);
    if (email.len == 0) jtext(sb_json_obj_get(header, "channelHandle"), &email);
    best_thumb(thumbs_of(sb_json_obj_get(header, "accountPhoto")), 64, &avatar);

    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "name", name.data ? name.data : "");
    sb_jw_kv_str(&jw, "email", email.data ? email.data : "");
    sb_jw_kv_str(&jw, "avatar", avatar.data ? avatar.data : "");
    sb_jw_obj_end(&jw);
    sb_buf_free(&name); sb_buf_free(&email); sb_buf_free(&avatar);
    return !jw.failed;
}

size_t sb_parse_account_channels(const sb_json_t *data, sb_account_channel_t **out_channels) {
    *out_channels = NULL;
    node_vec_t items;
    collect_nodes(data, "accountItem", &items);
    if (items.len == 0) {
        free(items.items);
        return 0;
    }

    sb_account_channel_t *arr = calloc(items.len, sizeof(*arr));
    size_t count = 0;
    str_vec_t seen = { 0 };
    sb_buf_t name, handle, avatar;
    sb_buf_init(&name); sb_buf_init(&handle); sb_buf_init(&avatar);

    for (size_t i = 0; i < items.len; i++) {
        const sb_json_t *it = items.items[i];
        jtext(sb_json_obj_get(it, "accountName"), &name);
        if (name.len == 0) continue;

        const char *page_id = "";
        const sb_json_t *tokens = sb_json_ptr(it, "/serviceEndpoint/selectActiveIdentityEndpoint/supportedTokens");
        if (tokens && tokens->type == SB_JSON_ARR) {
            for (size_t k = 0; k < tokens->u.arr.len; k++) {
                const char *pid = sb_json_str(sb_json_ptr(tokens->u.arr.items[k], "/pageIdToken/pageId"), "");
                if (*pid) { page_id = pid; break; }
            }
        }

        char dkey[384];
        snprintf(dkey, sizeof(dkey), "%.200s:%.128s", name.data, page_id);
        if (str_vec_contains(&seen, dkey)) continue;
        str_vec_push(&seen, dkey, strlen(dkey));

        jtext(sb_json_obj_get(it, "channelHandle"), &handle);
        best_thumb(thumbs_of(sb_json_obj_get(it, "accountPhoto")), 64, &avatar);
        bool sel = false;
        (void)sb_json_as_bool(sb_json_obj_get(it, "isSelected"), &sel);

        arr[count].name = xstrdup(name.data);
        arr[count].handle = xstrdup(handle.data ? handle.data : "");
        arr[count].avatar = xstrdup(avatar.data ? avatar.data : "");
        arr[count].page_id = xstrdup(page_id);
        arr[count].selected = sel;
        count++;
    }

    sb_buf_free(&name); sb_buf_free(&handle); sb_buf_free(&avatar);
    str_vec_free(&seen);
    free(items.items);
    if (count == 0) {
        free(arr);
        return 0;
    }
    *out_channels = arr;
    return count;
}

bool sb_parse_add_to_playlist(const sb_json_t *data, sb_buf_t *out_json) {
    sb_buf_clear(out_json);
    sb_jw_t jw;
    sb_jw_init(&jw, out_json, false);
    sb_jw_obj_begin(&jw);
    sb_jw_key(&jw, "playlists");
    sb_jw_arr_begin(&jw);

    node_vec_t opts;
    collect_nodes(data, "playlistAddToOptionRenderer", &opts);
    str_vec_t seen = { 0 };
    sb_buf_t title, cnt;
    sb_buf_init(&title); sb_buf_init(&cnt);

    for (size_t i = 0; i < opts.len; i++) {
        const sb_json_t *opt = opts.items[i];
        const char *id = jstr(opt, "playlistId");
        if (!*id || str_vec_contains(&seen, id)) continue;
        str_vec_push(&seen, id, strlen(id));

        jtext(sb_json_obj_get(opt, "title"), &title);
        jtext(sb_json_obj_get(opt, "shortBylineText"), &cnt);

        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "playlistId", id);
        sb_jw_kv_str(&jw, "title", title.data ? title.data : "");
        sb_jw_kv_str(&jw, "count", cnt.data ? cnt.data : "");
        if (strcmp(jstr(opt, "containsSelectedVideos"), "ALL") == 0) {
            sb_jw_kv_bool(&jw, "hasTrack", true);
        }
        sb_jw_obj_end(&jw);
    }

    sb_jw_arr_end(&jw);
    sb_jw_obj_end(&jw);

    sb_buf_free(&title); sb_buf_free(&cnt);
    str_vec_free(&seen);
    free(opts.items);
    return !jw.failed;
}

const char *sb_parse_playlist_edit_result(const sb_json_t *res) {
    const char *status = jstr(res, "status");
    if (strcmp(status, "STATUS_SUCCEEDED") == 0) return "added";
    if (first_node(res, "notificationActionRenderer") != NULL ||
        strcmp(status, "STATUS_FAILED") == 0) {
        return "duplicate";
    }
    return "failed";
}
