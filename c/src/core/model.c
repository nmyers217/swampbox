#include "core/model.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

const char *sb_engine_status_str(sb_engine_status_t s) {
    switch (s) {
    case SB_ENGINE_STOPPED:  return "stopped";
    case SB_ENGINE_STARTING: return "starting";
    case SB_ENGINE_READY:    return "ready";
    case SB_ENGINE_SIGNIN:   return "signin";
    case SB_ENGINE_ERROR:    return "error";
    }
    return "stopped";
}

const char *sb_repeat_mode_str(sb_repeat_mode_t m) {
    switch (m) {
    case SB_REPEAT_NONE: return "NONE";
    case SB_REPEAT_ALL:  return "ALL";
    case SB_REPEAT_ONE:  return "ONE";
    }
    return "NONE";
}

bool sb_repeat_mode_parse(const char *s, sb_repeat_mode_t *out) {
    if (!s || !out) return false;
    if (strcmp(s, "NONE") == 0) { *out = SB_REPEAT_NONE; return true; }
    if (strcmp(s, "ALL") == 0)  { *out = SB_REPEAT_ALL;  return true; }
    if (strcmp(s, "ONE") == 0)  { *out = SB_REPEAT_ONE;  return true; }
    return false;
}

const char *sb_like_status_str(sb_like_status_t l) {
    switch (l) {
    case SB_LIKE_LIKE:        return "LIKE";
    case SB_LIKE_DISLIKE:     return "DISLIKE";
    case SB_LIKE_INDIFFERENT: return "INDIFFERENT";
    }
    return "INDIFFERENT";
}

bool sb_like_status_parse(const char *s, sb_like_status_t *out) {
    if (!s || !out) return false;
    if (strcmp(s, "LIKE") == 0)        { *out = SB_LIKE_LIKE;        return true; }
    if (strcmp(s, "DISLIKE") == 0)     { *out = SB_LIKE_DISLIKE;     return true; }
    if (strcmp(s, "INDIFFERENT") == 0) { *out = SB_LIKE_INDIFFERENT; return true; }
    return false;
}

bool sb_transport_parse(const char *s, sb_transport_t *out) {
    if (!s || !out) return false;
    if (strcmp(s, "play") == 0)     { *out = SB_TRANSPORT_PLAY;     return true; }
    if (strcmp(s, "pause") == 0)    { *out = SB_TRANSPORT_PAUSE;    return true; }
    if (strcmp(s, "toggle") == 0)   { *out = SB_TRANSPORT_TOGGLE;   return true; }
    if (strcmp(s, "next") == 0)     { *out = SB_TRANSPORT_NEXT;     return true; }
    if (strcmp(s, "previous") == 0) { *out = SB_TRANSPORT_PREVIOUS; return true; }
    return false;
}

bool sb_library_section_parse(const char *s, sb_library_section_t *out) {
    if (!s || !out) return false;
    if (strcmp(s, "playlists") == 0) { *out = SB_LIB_PLAYLISTS; return true; }
    if (strcmp(s, "songs") == 0)     { *out = SB_LIB_SONGS;     return true; }
    if (strcmp(s, "albums") == 0)    { *out = SB_LIB_ALBUMS;    return true; }
    if (strcmp(s, "artists") == 0)   { *out = SB_LIB_ARTISTS;   return true; }
    if (strcmp(s, "history") == 0)   { *out = SB_LIB_HISTORY;   return true; }
    return false;
}

bool sb_queue_add_mode_parse(const char *s, sb_queue_add_mode_t *out) {
    if (!s || !out) return false;
    if (strcmp(s, "next") == 0) { *out = SB_QADD_NEXT; return true; }
    if (strcmp(s, "end") == 0)  { *out = SB_QADD_END;  return true; }
    return false;
}

bool sb_search_filter_parse(const char *s, sb_search_filter_t *out) {
    if (!s || !out) return false;
    if (strcmp(s, "songs") == 0)     { *out = SB_SEARCH_SONGS;     return true; }
    if (strcmp(s, "videos") == 0)    { *out = SB_SEARCH_VIDEOS;    return true; }
    if (strcmp(s, "albums") == 0)    { *out = SB_SEARCH_ALBUMS;    return true; }
    if (strcmp(s, "artists") == 0)   { *out = SB_SEARCH_ARTISTS;   return true; }
    if (strcmp(s, "playlists") == 0) { *out = SB_SEARCH_PLAYLISTS; return true; }
    return false;
}

void sb_track_init(sb_track_t *t) {
    memset(t, 0, sizeof(*t));
    t->kind = xstrdup("song");
}

void sb_track_free(sb_track_t *t) {
    if (!t) return;
    free(t->kind);
    free(t->video_id);
    free(t->title);
    for (size_t i = 0; i < t->artist_count; i++) {
        free(t->artists[i].name);
        free(t->artists[i].id);
    }
    free(t->artists);
    free(t->album.name);
    free(t->album.id);
    free(t->thumb);
    free(t->playlist_id);
    free(t->params);
    free(t->like_status);
    free(t->radio_json);
    memset(t, 0, sizeof(*t));
}

bool sb_track_add_artist(sb_track_t *t, const char *name, const char *id) {
    if (!t || !name) return false;
    sb_track_ref_t *p = realloc(t->artists, (t->artist_count + 1) * sizeof(*p));
    if (!p) return false;
    t->artists = p;
    t->artists[t->artist_count].name = xstrdup(name);
    t->artists[t->artist_count].id = xstrdup(id ? id : "");
    if (!t->artists[t->artist_count].name || !t->artists[t->artist_count].id) {
        free(t->artists[t->artist_count].name);
        free(t->artists[t->artist_count].id);
        return false;
    }
    t->artist_count++;
    return true;
}

bool sb_track_clone(const sb_track_t *src, sb_track_t *dst) {
    memset(dst, 0, sizeof(*dst));
    if (!src) return false;
    dst->kind = xstrdup(src->kind ? src->kind : "song");
    dst->video_id = xstrdup(src->video_id ? src->video_id : "");
    dst->title = xstrdup(src->title ? src->title : "");
    dst->duration = src->duration;
    dst->thumb = xstrdup(src->thumb ? src->thumb : "");
    dst->playlist_id = xstrdup(src->playlist_id ? src->playlist_id : "");
    dst->params = xstrdup(src->params ? src->params : "");
    if (src->like_status) dst->like_status = xstrdup(src->like_status);
    if (src->radio_json) dst->radio_json = xstrdup(src->radio_json);
    if (src->has_album) {
        dst->has_album = true;
        dst->album.name = xstrdup(src->album.name ? src->album.name : "");
        dst->album.id = xstrdup(src->album.id ? src->album.id : "");
    }
    for (size_t i = 0; i < src->artist_count; i++) {
        if (!sb_track_add_artist(dst, src->artists[i].name, src->artists[i].id)) {
            sb_track_free(dst);
            return false;
        }
    }
    return true;
}

bool sb_track_minimal(sb_track_t *t, const char *video_id, const char *playlist_id, const char *params) {
    sb_track_init(t);
    t->video_id = xstrdup(video_id ? video_id : "");
    t->title = xstrdup("");
    t->thumb = xstrdup("");
    t->playlist_id = xstrdup(playlist_id ? playlist_id : "");
    t->params = xstrdup(params ? params : "");
    return t->video_id != NULL;
}

bool sb_track_from_json(const sb_json_t *obj, sb_track_t *out) {
    memset(out, 0, sizeof(*out));
    if (!obj || obj->type != SB_JSON_OBJ) return false;
    const char *vid = sb_json_str(sb_json_obj_get(obj, "videoId"), "");
    if (!*vid) return false;

    out->kind = xstrdup(sb_json_str(sb_json_obj_get(obj, "kind"), "song"));
    out->video_id = xstrdup(vid);
    out->title = xstrdup(sb_json_str(sb_json_obj_get(obj, "title"), ""));
    out->thumb = xstrdup(sb_json_str(sb_json_obj_get(obj, "thumb"), ""));
    out->playlist_id = xstrdup(sb_json_str(sb_json_obj_get(obj, "playlistId"), ""));
    out->params = xstrdup(sb_json_str(sb_json_obj_get(obj, "params"), ""));
    (void)sb_json_as_f64(sb_json_obj_get(obj, "duration"), &out->duration);

    const char *ls = NULL;
    if (sb_json_as_str(sb_json_obj_get(obj, "likeStatus"), &ls, NULL) && *ls) {
        out->like_status = xstrdup(ls);
    }

    const sb_json_t *artists = sb_json_obj_get(obj, "artists");
    if (artists && artists->type == SB_JSON_ARR) {
        for (size_t i = 0; i < artists->u.arr.len; i++) {
            const sb_json_t *a = artists->u.arr.items[i];
            if (a && a->type == SB_JSON_OBJ) {
                sb_track_add_artist(out,
                                    sb_json_str(sb_json_obj_get(a, "name"), ""),
                                    sb_json_str(sb_json_obj_get(a, "id"), ""));
            }
        }
    }

    const sb_json_t *alb = sb_json_obj_get(obj, "album");
    if (alb && alb->type == SB_JSON_OBJ) {
        out->has_album = true;
        out->album.name = xstrdup(sb_json_str(sb_json_obj_get(alb, "name"), ""));
        out->album.id = xstrdup(sb_json_str(sb_json_obj_get(alb, "id"), ""));
    }

    const sb_json_t *radio = sb_json_obj_get(obj, "radio");
    if (radio && radio->type == SB_JSON_OBJ) {
        sb_buf_t rbuf;
        sb_buf_init(&rbuf);
        sb_jw_t rjw;
        sb_jw_init(&rjw, &rbuf, false);
        if (sb_jw_value(&rjw, radio) && rbuf.len > 0) {
            out->radio_json = sb_buf_detach(&rbuf, NULL);
        } else {
            sb_buf_free(&rbuf);
        }
    }
    return true;
}

bool sb_track_write_json(sb_jw_t *jw, const sb_track_t *t) {
    if (!jw || !t) return false;
    sb_jw_obj_begin(jw);
    sb_jw_kv_str(jw, "kind", t->kind ? t->kind : "song");
    sb_jw_kv_str(jw, "videoId", t->video_id ? t->video_id : "");
    sb_jw_kv_str(jw, "title", t->title ? t->title : "");

    sb_jw_key(jw, "artists");
    sb_jw_arr_begin(jw);
    for (size_t i = 0; i < t->artist_count; i++) {
        sb_jw_obj_begin(jw);
        sb_jw_kv_str(jw, "name", t->artists[i].name ? t->artists[i].name : "");
        sb_jw_kv_str(jw, "id", t->artists[i].id ? t->artists[i].id : "");
        sb_jw_obj_end(jw);
    }
    sb_jw_arr_end(jw);

    if (t->has_album) {
        sb_jw_key(jw, "album");
        sb_jw_obj_begin(jw);
        sb_jw_kv_str(jw, "name", t->album.name ? t->album.name : "");
        sb_jw_kv_str(jw, "id", t->album.id ? t->album.id : "");
        sb_jw_obj_end(jw);
    } else {
        sb_jw_kv_null(jw, "album");
    }

    sb_jw_kv_f64(jw, "duration", t->duration);
    sb_jw_kv_str(jw, "thumb", t->thumb ? t->thumb : "");
    sb_jw_kv_str(jw, "playlistId", t->playlist_id ? t->playlist_id : "");
    sb_jw_kv_str(jw, "params", t->params ? t->params : "");
    if (t->like_status && *t->like_status) {
        sb_jw_kv_str(jw, "likeStatus", t->like_status);
    }
    if (t->radio_json && *t->radio_json) {
        sb_jw_key(jw, "radio");
        sb_jw_raw(jw, t->radio_json, strlen(t->radio_json));
    }
    return sb_jw_obj_end(jw);
}

void sb_track_format_artists(const sb_track_t *t, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!t) return;
    bool first = true;
    for (size_t i = 0; i < t->artist_count; i++) {
        if (!t->artists[i].name || !*t->artists[i].name) continue;
        if (!first) sb_buf_append_str(out, ", ");
        sb_buf_append_str(out, t->artists[i].name);
        first = false;
    }
}

void sb_track_list_init(sb_track_list_t *l) {
    memset(l, 0, sizeof(*l));
}

void sb_track_list_free(sb_track_list_t *l) {
    if (!l) return;
    for (size_t i = 0; i < l->len; i++) {
        sb_track_free(&l->items[i]);
    }
    free(l->items);
    memset(l, 0, sizeof(*l));
}

bool sb_track_list_push_take(sb_track_list_t *l, sb_track_t *t) {
    if (!l || !t) return false;
    if (l->len == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 16;
        sb_track_t *p = realloc(l->items, nc * sizeof(*p));
        if (!p) return false;
        l->items = p;
        l->cap = nc;
    }
    l->items[l->len++] = *t;
    memset(t, 0, sizeof(*t));
    return true;
}

bool sb_track_list_push_clone(sb_track_list_t *l, const sb_track_t *t) {
    sb_track_t copy;
    if (!sb_track_clone(t, &copy)) return false;
    if (!sb_track_list_push_take(l, &copy)) {
        sb_track_free(&copy);
        return false;
    }
    return true;
}

bool sb_track_list_clone(const sb_track_list_t *src, sb_track_list_t *dst) {
    sb_track_list_init(dst);
    for (size_t i = 0; i < src->len; i++) {
        if (!sb_track_list_push_clone(dst, &src->items[i])) {
            sb_track_list_free(dst);
            return false;
        }
    }
    return true;
}

void sb_channel_free(sb_account_channel_t *ch) {
    if (!ch) return;
    free(ch->name);
    free(ch->handle);
    free(ch->avatar);
    free(ch->page_id);
    memset(ch, 0, sizeof(*ch));
}

bool sb_channel_write_json(sb_jw_t *jw, const sb_account_channel_t *ch) {
    sb_jw_obj_begin(jw);
    sb_jw_kv_str(jw, "name", ch->name ? ch->name : "");
    sb_jw_kv_str(jw, "handle", ch->handle ? ch->handle : "");
    sb_jw_kv_str(jw, "avatar", ch->avatar ? ch->avatar : "");
    sb_jw_kv_str(jw, "pageId", ch->page_id ? ch->page_id : "");
    sb_jw_kv_bool(jw, "selected", ch->selected);
    return sb_jw_obj_end(jw);
}

void sb_eq_config_init(sb_eq_config_t *eq) {
    memset(eq, 0, sizeof(*eq));
}

bool sb_eq_config_from_json(const sb_json_t *obj, sb_eq_config_t *out) {
    sb_eq_config_init(out);
    if (!obj || obj->type != SB_JSON_OBJ) return false;
    (void)sb_json_as_bool(sb_json_obj_get(obj, "enabled"), &out->enabled);
    (void)sb_json_as_f64(sb_json_obj_get(obj, "preamp"), &out->preamp);
    (void)sb_json_as_bool(sb_json_obj_get(obj, "loudness"), &out->loudness);
    const sb_json_t *bands = sb_json_obj_get(obj, "bands");
    if (bands && bands->type == SB_JSON_ARR) {
        size_t n = bands->u.arr.len < 10 ? bands->u.arr.len : 10;
        for (size_t i = 0; i < n; i++) {
            (void)sb_json_as_f64(bands->u.arr.items[i], &out->bands[i]);
        }
    }
    return true;
}

bool sb_eq_config_write_json(sb_jw_t *jw, const sb_eq_config_t *eq) {
    sb_jw_obj_begin(jw);
    sb_jw_kv_bool(jw, "enabled", eq->enabled);
    sb_jw_key(jw, "bands");
    sb_jw_arr_begin(jw);
    for (int i = 0; i < 10; i++) sb_jw_f64(jw, eq->bands[i]);
    sb_jw_arr_end(jw);
    sb_jw_kv_f64(jw, "preamp", eq->preamp);
    sb_jw_kv_bool(jw, "loudness", eq->loudness);
    return sb_jw_obj_end(jw);
}

void sb_start_config_init(sb_start_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->normalize_loudness = true;
    cfg->offline_max_mb = 2048;
}

void sb_start_config_from_json(const sb_json_t *obj, sb_start_config_t *out) {
    sb_start_config_init(out);
    if (!obj || obj->type != SB_JSON_OBJ) return;

    (void)sb_json_as_bool(sb_json_obj_get(obj, "startPaused"), &out->start_paused);
    const sb_json_t *sv = sb_json_obj_get(obj, "startVolume");
    if (sv) {
        uint64_t v = 0;
        const char *s = NULL;
        if (sb_json_as_u64(sv, &v)) {
            out->has_start_volume = true;
            out->start_volume = (uint8_t)(v > 100 ? 100 : v);
        } else if (sb_json_as_str(sv, &s, NULL) && s && *s) {
            char *endp = NULL;
            unsigned long pv = strtoul(s, &endp, 10);
            if (endp != s) {
                out->has_start_volume = true;
                out->start_volume = (uint8_t)(pv > 100 ? 100 : pv);
            }
        }
    }

    const char *br = sb_json_str(sb_json_obj_get(obj, "browser"), "");
    if (*br) {
        size_t n = strlen(br);
        if (n >= sizeof(out->browser)) n = sizeof(out->browser) - 1;
        memcpy(out->browser, br, n);
        out->browser[n] = '\0';
    }
    (void)sb_json_as_bool(sb_json_obj_get(obj, "normalizeLoudness"), &out->normalize_loudness);
    uint64_t cf = 0;
    if (sb_json_as_u64(sb_json_obj_get(obj, "crossfadeSecs"), &cf)) {
        out->crossfade_secs = (uint8_t)(cf > 255 ? 255 : cf);
    }
    (void)sb_json_as_bool(sb_json_obj_get(obj, "trimSilence"), &out->trim_silence);
    uint64_t omb = 0;
    if (sb_json_as_u64(sb_json_obj_get(obj, "offlineMaxMb"), &omb)) {
        out->offline_max_mb = omb;
    }
}
