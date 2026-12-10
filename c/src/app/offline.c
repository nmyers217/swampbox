#include "app/offline.h"
#include "core/config.h"
#include "core/json.h"
#include "core/log.h"

#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SB_OFFLINE_INDEX_VERSION 1U
#define SB_OFFLINE_DOWNLOAD_TIMEOUT_MS 120000U
#define SB_OFFLINE_MAX_INDEX_BYTES (16U * 1024U * 1024U)

typedef struct {
    sb_track_t track;
    char *file_name;
    uint64_t size_bytes;
    char *mime;
    uint32_t itag;
    double duration_secs;
    bool has_loudness_db;
    double loudness_db;
    uint64_t downloaded_at_ms;
    bool pinned_direct;
} offline_track_t;

typedef struct {
    sb_track_t track;
    bool direct_pin;
} download_job_t;

struct sb_offline {
    char root_dir[SB_PATH_MAX];
    char tracks_dir[SB_PATH_MAX];
    char index_path[SB_PATH_MAX];

    atomic_uint_fast64_t max_bytes;
    atomic_uint_fast64_t generation;
    atomic_bool shutting_down;
    size_t concurrency;

    sb_http_t *http;
    sb_stream_resolver_t *streams;
    sb_art_t *art;
    sb_offline_emit_fn emit_cb;
    void *emit_ud;

    pthread_mutex_t mu;
    pthread_cond_t threads_cv;
    size_t active_threads;

    offline_track_t *tracks;
    size_t track_len;
    size_t track_cap;

    sb_offline_collection_t *collections;
    size_t col_len;
    size_t col_cap;

    download_job_t *pending;
    size_t pending_len;
    size_t pending_cap;

    download_job_t *active;
    size_t active_len;
    size_t active_cap;

    size_t total_in_batch;
    size_t completed_in_batch;
    size_t failed_in_batch;
    char last_error[256];
};

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void offline_track_free(offline_track_t *e) {
    if (!e) return;
    sb_track_free(&e->track);
    free(e->file_name);
    free(e->mime);
    memset(e, 0, sizeof(*e));
}

void sb_offline_collection_free(sb_offline_collection_t *c) {
    if (!c) return;
    free(c->id);
    free(c->kind);
    free(c->title);
    free(c->subtitle);
    free(c->thumb);
    free(c->playlist_id);
    for (size_t i = 0; i < c->track_id_count; i++) {
        free(c->track_ids[i]);
    }
    free(c->track_ids);
    memset(c, 0, sizeof(*c));
}

static bool collection_clone(const sb_offline_collection_t *src, sb_offline_collection_t *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->id = xstrdup(src->id ? src->id : "");
    dst->kind = xstrdup(src->kind ? src->kind : "playlist");
    dst->title = xstrdup(src->title ? src->title : "");
    dst->subtitle = xstrdup(src->subtitle ? src->subtitle : "");
    dst->thumb = xstrdup(src->thumb ? src->thumb : "");
    dst->playlist_id = xstrdup(src->playlist_id ? src->playlist_id : "");
    dst->pinned_at_ms = src->pinned_at_ms;
    if (src->track_id_count > 0 && src->track_ids) {
        dst->track_ids = calloc(src->track_id_count, sizeof(char *));
        if (!dst->track_ids) {
            sb_offline_collection_free(dst);
            return false;
        }
        for (size_t i = 0; i < src->track_id_count; i++) {
            dst->track_ids[i] = xstrdup(src->track_ids[i] ? src->track_ids[i] : "");
        }
        dst->track_id_count = src->track_id_count;
    }
    return true;
}

static void job_free(download_job_t *j) {
    if (!j) return;
    sb_track_free(&j->track);
    memset(j, 0, sizeof(*j));
}

static void merge_track_meta(sb_track_t *dst, const sb_track_t *src) {
    if ((!dst->title || !dst->title[0]) && src->title && src->title[0]) {
        free(dst->title);
        dst->title = xstrdup(src->title);
    }
    if (dst->artist_count == 0 && src->artist_count > 0) {
        for (size_t i = 0; i < src->artist_count; i++) {
            (void)sb_track_add_artist(dst, src->artists[i].name, src->artists[i].id);
        }
    }
    if (!dst->has_album && src->has_album) {
        dst->has_album = true;
        dst->album.name = xstrdup(src->album.name ? src->album.name : "");
        dst->album.id = src->album.id ? xstrdup(src->album.id) : NULL;
    }
    if (dst->duration <= 0.0 && src->duration > 0.0) {
        dst->duration = src->duration;
    }
    if ((!dst->thumb || !dst->thumb[0]) && src->thumb && src->thumb[0]) {
        free(dst->thumb);
        dst->thumb = xstrdup(src->thumb);
    }
}

static offline_track_t *find_track_locked(sb_offline_t *st, const char *vid) {
    if (!vid || !vid[0]) return NULL;
    for (size_t i = 0; i < st->track_len; i++) {
        if (st->tracks[i].track.video_id && strcmp(st->tracks[i].track.video_id, vid) == 0) {
            return &st->tracks[i];
        }
    }
    return NULL;
}

static sb_offline_collection_t *find_collection_locked(sb_offline_t *st, const char *cid) {
    if (!cid || !cid[0]) return NULL;
    for (size_t i = 0; i < st->col_len; i++) {
        if (st->collections[i].id && strcmp(st->collections[i].id, cid) == 0) {
            return &st->collections[i];
        }
    }
    return NULL;
}

static download_job_t *find_job_locked(download_job_t *arr, size_t len, const char *vid) {
    if (!vid || !vid[0]) return NULL;
    for (size_t i = 0; i < len; i++) {
        if (arr[i].track.video_id && strcmp(arr[i].track.video_id, vid) == 0) {
            return &arr[i];
        }
    }
    return NULL;
}

static bool upsert_track_locked(sb_offline_t *st, offline_track_t *entry) {
    offline_track_t *ex = find_track_locked(st, entry->track.video_id);
    if (ex) {
        offline_track_free(ex);
        *ex = *entry;
        memset(entry, 0, sizeof(*entry));
        return true;
    }
    if (st->track_len == st->track_cap) {
        size_t ncap = st->track_cap ? st->track_cap * 2 : 16;
        offline_track_t *nv = realloc(st->tracks, ncap * sizeof(*nv));
        if (!nv) return false;
        st->tracks = nv;
        st->track_cap = ncap;
    }
    st->tracks[st->track_len++] = *entry;
    memset(entry, 0, sizeof(*entry));
    return true;
}

static bool upsert_collection_locked(sb_offline_t *st, sb_offline_collection_t *col) {
    sb_offline_collection_t *ex = find_collection_locked(st, col->id);
    if (ex) {
        sb_offline_collection_free(ex);
        *ex = *col;
        memset(col, 0, sizeof(*col));
        return true;
    }
    if (st->col_len == st->col_cap) {
        size_t ncap = st->col_cap ? st->col_cap * 2 : 8;
        sb_offline_collection_t *nv = realloc(st->collections, ncap * sizeof(*nv));
        if (!nv) return false;
        st->collections = nv;
        st->col_cap = ncap;
    }
    st->collections[st->col_len++] = *col;
    memset(col, 0, sizeof(*col));
    return true;
}

static bool push_pending_locked(sb_offline_t *st, download_job_t *job) {
    if (st->pending_len == st->pending_cap) {
        size_t ncap = st->pending_cap ? st->pending_cap * 2 : 16;
        download_job_t *nv = realloc(st->pending, ncap * sizeof(*nv));
        if (!nv) return false;
        st->pending = nv;
        st->pending_cap = ncap;
    }
    st->pending[st->pending_len++] = *job;
    memset(job, 0, sizeof(*job));
    return true;
}

static bool push_active_locked(sb_offline_t *st, const download_job_t *job) {
    download_job_t copy;
    memset(&copy, 0, sizeof(copy));
    if (!sb_track_clone(&job->track, &copy.track)) return false;
    copy.direct_pin = job->direct_pin;
    if (st->active_len == st->active_cap) {
        size_t ncap = st->active_cap ? st->active_cap * 2 : 8;
        download_job_t *nv = realloc(st->active, ncap * sizeof(*nv));
        if (!nv) {
            job_free(&copy);
            return false;
        }
        st->active = nv;
        st->active_cap = ncap;
    }
    st->active[st->active_len++] = copy;
    return true;
}

static bool remove_active_locked(sb_offline_t *st, const char *vid, bool *was_direct_out) {
    if (was_direct_out) *was_direct_out = false;
    for (size_t i = 0; i < st->active_len; i++) {
        if (st->active[i].track.video_id && strcmp(st->active[i].track.video_id, vid) == 0) {
            if (was_direct_out) *was_direct_out = st->active[i].direct_pin;
            job_free(&st->active[i]);
            if (i + 1 < st->active_len) {
                memmove(&st->active[i], &st->active[i + 1],
                        (st->active_len - i - 1) * sizeof(download_job_t));
            }
            st->active_len--;
            return true;
        }
    }
    return false;
}

static uint64_t total_bytes_locked(const sb_offline_t *st) {
    uint64_t total = 0;
    for (size_t i = 0; i < st->track_len; i++) {
        total += st->tracks[i].size_bytes;
    }
    return total;
}

static bool is_referenced_by_collection_locked(const sb_offline_t *st, const char *vid) {
    for (size_t i = 0; i < st->col_len; i++) {
        const sb_offline_collection_t *c = &st->collections[i];
        for (size_t j = 0; j < c->track_id_count; j++) {
            if (c->track_ids[j] && strcmp(c->track_ids[j], vid) == 0) {
                return true;
            }
        }
    }
    return false;
}

static void gc_unreferenced_locked(sb_offline_t *st) {
    /* Prune unreferenced cached tracks and delete their files on disk. */
    size_t w = 0;
    for (size_t i = 0; i < st->track_len; i++) {
        offline_track_t *e = &st->tracks[i];
        bool keep = e->pinned_direct ||
                    is_referenced_by_collection_locked(st, e->track.video_id);
        if (keep) {
            if (w != i) st->tracks[w] = *e;
            w++;
        } else {
            if (e->file_name && e->file_name[0]) {
                char path[SB_PATH_MAX];
                if (snprintf(path, sizeof(path), "%s/%s", st->tracks_dir, e->file_name) < (int)sizeof(path)) {
                    (void)unlink(path);
                }
            }
            offline_track_free(e);
        }
    }
    st->track_len = w;

    /* Prune unreferenced pending download jobs. */
    size_t pw = 0;
    for (size_t i = 0; i < st->pending_len; i++) {
        download_job_t *j = &st->pending[i];
        bool keep = j->direct_pin ||
                    is_referenced_by_collection_locked(st, j->track.video_id);
        if (keep) {
            if (pw != i) st->pending[pw] = *j;
            pw++;
        } else {
            job_free(j);
        }
    }
    st->pending_len = pw;
}

static void reset_batch_if_idle_locked(sb_offline_t *st) {
    if (st->active_len == 0 && st->pending_len == 0) {
        st->total_in_batch = 0;
        st->completed_in_batch = 0;
        st->failed_in_batch = 0;
    }
}

static void save_index_locked(const sb_offline_t *st) {
    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, true);

    sb_jw_obj_begin(&jw);
    sb_jw_kv_u64(&jw, "version", SB_OFFLINE_INDEX_VERSION);

    sb_jw_key(&jw, "tracks");
    sb_jw_obj_begin(&jw);
    for (size_t i = 0; i < st->track_len; i++) {
        const offline_track_t *e = &st->tracks[i];
        if (!e->track.video_id || !e->track.video_id[0]) continue;
        sb_jw_key(&jw, e->track.video_id);
        sb_jw_obj_begin(&jw);
        sb_jw_key(&jw, "track");
        sb_track_write_json(&jw, &e->track);
        sb_jw_kv_str(&jw, "fileName", e->file_name ? e->file_name : "");
        sb_jw_kv_u64(&jw, "sizeBytes", e->size_bytes);
        sb_jw_kv_str(&jw, "mime", e->mime ? e->mime : "");
        sb_jw_kv_u64(&jw, "itag", e->itag);
        sb_jw_kv_f64(&jw, "durationSecs", isfinite(e->duration_secs) ? e->duration_secs : 0.0);
        sb_jw_key(&jw, "loudnessDb");
        if (e->has_loudness_db && isfinite(e->loudness_db)) {
            sb_jw_f64(&jw, e->loudness_db);
        } else {
            sb_jw_null(&jw);
        }
        sb_jw_kv_u64(&jw, "downloadedAtMs", e->downloaded_at_ms);
        sb_jw_kv_bool(&jw, "pinnedDirect", e->pinned_direct);
        sb_jw_obj_end(&jw);
    }
    sb_jw_obj_end(&jw);

    sb_jw_key(&jw, "collections");
    sb_jw_obj_begin(&jw);
    for (size_t i = 0; i < st->col_len; i++) {
        const sb_offline_collection_t *c = &st->collections[i];
        if (!c->id || !c->id[0]) continue;
        sb_jw_key(&jw, c->id);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "id", c->id);
        sb_jw_kv_str(&jw, "kind", c->kind ? c->kind : "playlist");
        sb_jw_kv_str(&jw, "title", c->title ? c->title : "");
        sb_jw_kv_str(&jw, "subtitle", c->subtitle ? c->subtitle : "");
        sb_jw_kv_str(&jw, "thumb", c->thumb ? c->thumb : "");
        sb_jw_kv_str(&jw, "playlistId", c->playlist_id ? c->playlist_id : "");
        sb_jw_key(&jw, "trackIds");
        sb_jw_arr_begin(&jw);
        for (size_t j = 0; j < c->track_id_count; j++) {
            sb_jw_str(&jw, c->track_ids[j] ? c->track_ids[j] : "");
        }
        sb_jw_arr_end(&jw);
        sb_jw_kv_u64(&jw, "pinnedAtMs", c->pinned_at_ms);
        sb_jw_obj_end(&jw);
    }
    sb_jw_obj_end(&jw);

    sb_jw_obj_end(&jw);

    if (out.data) {
        (void)sb_write_atomic(st->index_path, out.data, out.len, 0600);
    }
    sb_buf_free(&out);
}

static void cleanup_stale_parts(const char *tracks_dir) {
    DIR *d = opendir(tracks_dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t len = strlen(de->d_name);
        if (len > 5 && strcmp(de->d_name + len - 5, ".part") == 0) {
            char path[SB_PATH_MAX];
            if (snprintf(path, sizeof(path), "%s/%s", tracks_dir, de->d_name) < (int)sizeof(path)) {
                (void)unlink(path);
            }
        }
    }
    closedir(d);
}

static void load_index_locked(sb_offline_t *st) {
    size_t raw_len = 0;
    char *raw = sb_read_file(st->index_path, SB_OFFLINE_MAX_INDEX_BYTES, &raw_len);
    if (!raw) return;

    sb_arena_t arena;
    sb_arena_init(&arena, 16384);
    sb_json_t *root = sb_json_parse(&arena, raw, raw_len, NULL, 0);
    free(raw);
    if (!root || root->type != SB_JSON_OBJ) {
        sb_arena_free(&arena);
        return;
    }

    uint64_t ver = 0;
    if (!sb_json_as_u64(sb_json_obj_get(root, "version"), &ver) || ver != SB_OFFLINE_INDEX_VERSION) {
        sb_arena_free(&arena);
        return;
    }

    bool pruned = false;
    const sb_json_t *tracks = sb_json_obj_get(root, "tracks");
    if (tracks && tracks->type == SB_JSON_OBJ) {
        for (size_t i = 0; i < tracks->u.obj.len; i++) {
            const sb_json_t *v = tracks->u.obj.entries[i].val;
            if (!v || v->type != SB_JSON_OBJ) continue;
            const char *fname = NULL;
            if (!sb_json_as_str(sb_json_obj_get(v, "fileName"), &fname, NULL) || !fname || !fname[0]) {
                continue;
            }
            char fpath[SB_PATH_MAX];
            if (snprintf(fpath, sizeof(fpath), "%s/%s", st->tracks_dir, fname) >= (int)sizeof(fpath) ||
                !file_exists(fpath)) {
                pruned = true;
                continue;
            }
            offline_track_t e;
            memset(&e, 0, sizeof(e));
            if (!sb_track_from_json(sb_json_obj_get(v, "track"), &e.track)) {
                continue;
            }
            e.file_name = xstrdup(fname);
            (void)sb_json_as_u64(sb_json_obj_get(v, "sizeBytes"), &e.size_bytes);
            const char *mime = NULL;
            if (sb_json_as_str(sb_json_obj_get(v, "mime"), &mime, NULL) && mime) {
                e.mime = xstrdup(mime);
            } else {
                e.mime = xstrdup("");
            }
            uint64_t itag = 0;
            if (sb_json_as_u64(sb_json_obj_get(v, "itag"), &itag)) e.itag = (uint32_t)itag;
            (void)sb_json_as_f64(sb_json_obj_get(v, "durationSecs"), &e.duration_secs);
            double ldb = 0.0;
            if (sb_json_as_f64(sb_json_obj_get(v, "loudnessDb"), &ldb)) {
                e.has_loudness_db = true;
                e.loudness_db = ldb;
            }
            (void)sb_json_as_u64(sb_json_obj_get(v, "downloadedAtMs"), &e.downloaded_at_ms);
            (void)sb_json_as_bool(sb_json_obj_get(v, "pinnedDirect"), &e.pinned_direct);
            if (!upsert_track_locked(st, &e)) {
                offline_track_free(&e);
            }
        }
    }

    const sb_json_t *cols = sb_json_obj_get(root, "collections");
    if (cols && cols->type == SB_JSON_OBJ) {
        for (size_t i = 0; i < cols->u.obj.len; i++) {
            const sb_json_t *v = cols->u.obj.entries[i].val;
            if (!v || v->type != SB_JSON_OBJ) continue;
            const char *id = NULL;
            if (!sb_json_as_str(sb_json_obj_get(v, "id"), &id, NULL) || !id || !id[0]) {
                id = cols->u.obj.entries[i].key;
            }
            sb_offline_collection_t c;
            memset(&c, 0, sizeof(c));
            c.id = xstrdup(id);
            const char *s = NULL;
            c.kind = xstrdup(sb_json_as_str(sb_json_obj_get(v, "kind"), &s, NULL) && s ? s : "playlist");
            c.title = xstrdup(sb_json_as_str(sb_json_obj_get(v, "title"), &s, NULL) && s ? s : "");
            c.subtitle = xstrdup(sb_json_as_str(sb_json_obj_get(v, "subtitle"), &s, NULL) && s ? s : "");
            c.thumb = xstrdup(sb_json_as_str(sb_json_obj_get(v, "thumb"), &s, NULL) && s ? s : "");
            c.playlist_id = xstrdup(sb_json_as_str(sb_json_obj_get(v, "playlistId"), &s, NULL) && s ? s : "");
            (void)sb_json_as_u64(sb_json_obj_get(v, "pinnedAtMs"), &c.pinned_at_ms);

            const sb_json_t *tids = sb_json_obj_get(v, "trackIds");
            if (tids && tids->type == SB_JSON_ARR && tids->u.arr.len > 0) {
                c.track_ids = calloc(tids->u.arr.len, sizeof(char *));
                if (c.track_ids) {
                    for (size_t j = 0; j < tids->u.arr.len; j++) {
                        const char *tid = NULL;
                        if (sb_json_as_str(tids->u.arr.items[j], &tid, NULL) && tid && tid[0]) {
                            c.track_ids[c.track_id_count++] = xstrdup(tid);
                        }
                    }
                }
            }
            if (!upsert_collection_locked(st, &c)) {
                sb_offline_collection_free(&c);
            }
        }
    }

    if (pruned) {
        save_index_locked(st);
    }
    sb_arena_free(&arena);
}

sb_offline_t *sb_offline_new(const char *offline_dir, uint64_t max_bytes, size_t concurrency,
                             sb_http_t *http, sb_stream_resolver_t *streams, sb_art_t *art,
                             sb_offline_emit_fn emit_cb, void *emit_ud) {
    if (!offline_dir || !offline_dir[0]) return NULL;
    sb_offline_t *st = calloc(1, sizeof(*st));
    if (!st) return NULL;

    snprintf(st->root_dir, sizeof(st->root_dir), "%s", offline_dir);
    snprintf(st->tracks_dir, sizeof(st->tracks_dir), "%.1000s/tracks", offline_dir);
    snprintf(st->index_path, sizeof(st->index_path), "%.1000s/index.json", offline_dir);

    (void)sb_mkdir_p(st->root_dir, 0700);
    (void)sb_mkdir_p(st->tracks_dir, 0700);
    cleanup_stale_parts(st->tracks_dir);

    atomic_init(&st->max_bytes, max_bytes);
    atomic_init(&st->generation, 0);
    atomic_init(&st->shutting_down, false);
    if (concurrency < 1) concurrency = 1;
    if (concurrency > 8) concurrency = 8;
    st->concurrency = concurrency;
    st->http = http;
    st->streams = streams;
    st->art = art;
    st->emit_cb = emit_cb;
    st->emit_ud = emit_ud;

    pthread_mutex_init(&st->mu, NULL);
    pthread_cond_init(&st->threads_cv, NULL);

    pthread_mutex_lock(&st->mu);
    load_index_locked(st);
    pthread_mutex_unlock(&st->mu);
    return st;
}

void sb_offline_free(sb_offline_t *st) {
    if (!st) return;
    atomic_store_explicit(&st->shutting_down, true, memory_order_release);
    atomic_fetch_add_explicit(&st->generation, 1, memory_order_acq_rel);

    pthread_mutex_lock(&st->mu);
    while (st->active_threads > 0) {
        pthread_cond_wait(&st->threads_cv, &st->mu);
    }
    for (size_t i = 0; i < st->track_len; i++) offline_track_free(&st->tracks[i]);
    free(st->tracks);
    for (size_t i = 0; i < st->col_len; i++) sb_offline_collection_free(&st->collections[i]);
    free(st->collections);
    for (size_t i = 0; i < st->pending_len; i++) job_free(&st->pending[i]);
    free(st->pending);
    for (size_t i = 0; i < st->active_len; i++) job_free(&st->active[i]);
    free(st->active);
    pthread_mutex_unlock(&st->mu);

    pthread_cond_destroy(&st->threads_cv);
    pthread_mutex_destroy(&st->mu);
    free(st);
}

void sb_offline_set_max_bytes(sb_offline_t *st, uint64_t max_bytes) {
    if (st) atomic_store_explicit(&st->max_bytes, max_bytes, memory_order_relaxed);
}

uint64_t sb_offline_max_bytes(const sb_offline_t *st) {
    return st ? atomic_load_explicit(&st->max_bytes, memory_order_relaxed) : 0;
}

bool sb_offline_get_playable(sb_offline_t *st, const char *video_id, sb_resolved_stream_t *out) {
    if (!st || !video_id || !video_id[0] || !out) return false;
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&st->mu);
    offline_track_t *e = find_track_locked(st, video_id);
    if (!e || !e->file_name) {
        pthread_mutex_unlock(&st->mu);
        return false;
    }

    char path[SB_PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s", st->tracks_dir, e->file_name) >= (int)sizeof(path) ||
        !file_exists(path)) {
        /* Prune missing file entry. */
        size_t idx = (size_t)(e - st->tracks);
        offline_track_free(e);
        if (idx + 1 < st->track_len) {
            memmove(&st->tracks[idx], &st->tracks[idx + 1],
                    (st->track_len - idx - 1) * sizeof(offline_track_t));
        }
        st->track_len--;
        save_index_locked(st);
        pthread_mutex_unlock(&st->mu);
        return false;
    }

    sb_buf_t url;
    sb_buf_init(&url);
    sb_buf_appendf(&url, "file://%s", path);
    out->url = url.data;
    out->user_agent = xstrdup("");
    out->itag = e->itag;
    out->mime = xstrdup(e->mime ? e->mime : "");
    out->duration_secs = e->duration_secs > 0.0 ? e->duration_secs : e->track.duration;
    out->has_loudness_db = e->has_loudness_db;
    out->loudness_db = e->loudness_db;
    out->title = xstrdup(e->track.title ? e->track.title : "");
    out->author = xstrdup((e->track.artist_count > 0 && e->track.artists[0].name)
                              ? e->track.artists[0].name
                              : "");
    pthread_mutex_unlock(&st->mu);
    return true;
}

bool sb_offline_is_cached(sb_offline_t *st, const char *video_id) {
    if (!st || !video_id || !video_id[0]) return false;
    pthread_mutex_lock(&st->mu);
    bool found = find_track_locked(st, video_id) != NULL;
    pthread_mutex_unlock(&st->mu);
    return found;
}

static void proxy_track_thumb(const sb_offline_t *st, sb_track_t *t) {
    if (!st->art || !t || !t->thumb || !t->thumb[0]) return;
    sb_buf_t proxied;
    sb_buf_init(&proxied);
    if (sb_art_proxy_url(st->art, t->thumb, &proxied) && proxied.data) {
        free(t->thumb);
        t->thumb = proxied.data;
    } else {
        sb_buf_free(&proxied);
    }
}

bool sb_offline_cached_track(sb_offline_t *st, const char *video_id, sb_track_t *out) {
    if (!st || !video_id || !out) return false;
    sb_track_init(out);
    pthread_mutex_lock(&st->mu);
    offline_track_t *e = find_track_locked(st, video_id);
    bool ok = e ? sb_track_clone(&e->track, out) : false;
    pthread_mutex_unlock(&st->mu);
    if (ok) proxy_track_thumb(st, out);
    return ok;
}

static int cmp_track_desc(const void *a, const void *b) {
    const offline_track_t *const *ea = a;
    const offline_track_t *const *eb = b;
    if ((*eb)->downloaded_at_ms > (*ea)->downloaded_at_ms) return 1;
    if ((*eb)->downloaded_at_ms < (*ea)->downloaded_at_ms) return -1;
    return 0;
}

static int cmp_col_desc(const void *a, const void *b) {
    const sb_offline_collection_t *const *ca = a;
    const sb_offline_collection_t *const *cb = b;
    if ((*cb)->pinned_at_ms > (*ca)->pinned_at_ms) return 1;
    if ((*cb)->pinned_at_ms < (*ca)->pinned_at_ms) return -1;
    return 0;
}

bool sb_offline_tracks_for_playback(sb_offline_t *st, const char *collection_id,
                                    sb_track_list_t *out) {
    if (!st || !out) return false;
    sb_track_list_init(out);

    pthread_mutex_lock(&st->mu);
    if (collection_id && collection_id[0]) {
        sb_offline_collection_t *c = find_collection_locked(st, collection_id);
        if (c) {
            for (size_t i = 0; i < c->track_id_count; i++) {
                offline_track_t *e = find_track_locked(st, c->track_ids[i]);
                if (e) (void)sb_track_list_push_clone(out, &e->track);
            }
        }
    } else if (st->track_len > 0) {
        const offline_track_t **sorted = malloc(st->track_len * sizeof(*sorted));
        if (sorted) {
            for (size_t i = 0; i < st->track_len; i++) sorted[i] = &st->tracks[i];
            qsort(sorted, st->track_len, sizeof(*sorted), cmp_track_desc);
            for (size_t i = 0; i < st->track_len; i++) {
                (void)sb_track_list_push_clone(out, &sorted[i]->track);
            }
            free(sorted);
        }
    }
    pthread_mutex_unlock(&st->mu);

    for (size_t i = 0; i < out->len; i++) {
        proxy_track_thumb(st, &out->items[i]);
    }
    return true;
}

static void write_proxied_str(const sb_offline_t *st, sb_jw_t *jw, const char *url) {
    if (!url || !url[0]) {
        sb_jw_str(jw, "");
        return;
    }
    if (st->art) {
        sb_buf_t proxied;
        sb_buf_init(&proxied);
        if (sb_art_proxy_url(st->art, url, &proxied) && proxied.data) {
            sb_jw_str(jw, proxied.data);
            sb_buf_free(&proxied);
            return;
        }
        sb_buf_free(&proxied);
    }
    sb_jw_str(jw, url);
}

bool sb_offline_snapshot_json(sb_offline_t *st, sb_buf_t *out) {
    if (!st || !out) return false;
    sb_buf_clear(out);

    pthread_mutex_lock(&st->mu);
    uint64_t total_bytes = total_bytes_locked(st);
    uint64_t max_bytes = sb_offline_max_bytes(st);

    const offline_track_t **entries = NULL;
    size_t n_entries = st->track_len;
    if (n_entries > 0) {
        entries = malloc(n_entries * sizeof(*entries));
        if (entries) {
            for (size_t i = 0; i < n_entries; i++) entries[i] = &st->tracks[i];
            qsort(entries, n_entries, sizeof(*entries), cmp_track_desc);
        } else {
            n_entries = 0;
        }
    }

    const sb_offline_collection_t **cols = NULL;
    size_t n_cols = st->col_len;
    if (n_cols > 0) {
        cols = malloc(n_cols * sizeof(*cols));
        if (cols) {
            for (size_t i = 0; i < n_cols; i++) cols[i] = &st->collections[i];
            qsort(cols, n_cols, sizeof(*cols), cmp_col_desc);
        } else {
            n_cols = 0;
        }
    }

    sb_jw_t jw;
    sb_jw_init(&jw, out, false);
    sb_jw_obj_begin(&jw);

    sb_jw_key(&jw, "trackIds");
    sb_jw_arr_begin(&jw);
    for (size_t i = 0; i < n_entries; i++) {
        sb_jw_str(&jw, entries[i]->track.video_id ? entries[i]->track.video_id : "");
    }
    sb_jw_arr_end(&jw);

    sb_jw_key(&jw, "tracks");
    sb_jw_arr_begin(&jw);
    for (size_t i = 0; i < n_entries; i++) {
        const offline_track_t *e = entries[i];
        const sb_track_t *t = &e->track;
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "kind", t->kind ? t->kind : "track");
        sb_jw_kv_str(&jw, "videoId", t->video_id ? t->video_id : "");
        sb_jw_kv_str(&jw, "title", t->title ? t->title : "");
        sb_jw_key(&jw, "artists");
        sb_jw_arr_begin(&jw);
        for (size_t a = 0; a < t->artist_count; a++) {
            sb_jw_obj_begin(&jw);
            sb_jw_kv_str(&jw, "name", t->artists[a].name ? t->artists[a].name : "");
            sb_jw_key(&jw, "id");
            if (t->artists[a].id && t->artists[a].id[0]) sb_jw_str(&jw, t->artists[a].id);
            else sb_jw_null(&jw);
            sb_jw_obj_end(&jw);
        }
        sb_jw_arr_end(&jw);
        sb_jw_key(&jw, "album");
        if (t->has_album) {
            sb_jw_obj_begin(&jw);
            sb_jw_kv_str(&jw, "name", t->album.name ? t->album.name : "");
            sb_jw_key(&jw, "id");
            if (t->album.id && t->album.id[0]) sb_jw_str(&jw, t->album.id);
            else sb_jw_null(&jw);
            sb_jw_obj_end(&jw);
        } else {
            sb_jw_null(&jw);
        }
        sb_jw_kv_f64(&jw, "duration", isfinite(t->duration) ? t->duration : 0.0);
        sb_jw_key(&jw, "thumb");
        write_proxied_str(st, &jw, t->thumb);
        sb_jw_kv_str(&jw, "playlistId", t->playlist_id ? t->playlist_id : "");
        sb_jw_kv_str(&jw, "params", t->params ? t->params : "");
        if (t->like_status && t->like_status[0]) {
            sb_jw_kv_str(&jw, "likeStatus", t->like_status);
        }
        if (t->radio_json && t->radio_json[0]) {
            sb_jw_key(&jw, "radio");
            sb_jw_raw(&jw, t->radio_json, strlen(t->radio_json));
        }
        sb_jw_kv_u64(&jw, "sizeBytes", e->size_bytes);
        sb_jw_kv_u64(&jw, "downloadedAtMs", e->downloaded_at_ms);
        sb_jw_kv_bool(&jw, "pinnedDirect", e->pinned_direct);
        sb_jw_kv_bool(&jw, "offline", true);
        sb_jw_obj_end(&jw);
    }
    sb_jw_arr_end(&jw);

    sb_jw_key(&jw, "collections");
    sb_jw_arr_begin(&jw);
    for (size_t i = 0; i < n_cols; i++) {
        const sb_offline_collection_t *c = cols[i];
        size_t cached_count = 0;
        uint64_t size_bytes = 0;
        for (size_t j = 0; j < c->track_id_count; j++) {
            offline_track_t *e = find_track_locked(st, c->track_ids[j]);
            if (e) {
                cached_count++;
                size_bytes += e->size_bytes;
            }
        }
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "id", c->id ? c->id : "");
        sb_jw_kv_str(&jw, "kind", c->kind ? c->kind : "playlist");
        sb_jw_kv_str(&jw, "title", c->title ? c->title : "");
        sb_jw_kv_str(&jw, "subtitle", c->subtitle ? c->subtitle : "");
        sb_jw_key(&jw, "thumb");
        write_proxied_str(st, &jw, c->thumb);
        sb_jw_kv_str(&jw, "playlistId", c->playlist_id ? c->playlist_id : "");
        sb_jw_kv_u64(&jw, "totalCount", c->track_id_count);
        sb_jw_kv_u64(&jw, "cachedCount", cached_count);
        sb_jw_kv_u64(&jw, "sizeBytes", size_bytes);
        sb_jw_kv_u64(&jw, "pinnedAtMs", c->pinned_at_ms);
        sb_jw_obj_end(&jw);
    }
    sb_jw_arr_end(&jw);

    bool downloading = (st->active_len > 0 || st->pending_len > 0);
    const char *active_vid = (st->active_len > 0 && st->active[0].track.video_id)
                                 ? st->active[0].track.video_id
                                 : "";

    sb_jw_kv_u64(&jw, "totalBytes", total_bytes);
    sb_jw_kv_u64(&jw, "trackCount", n_entries);
    sb_jw_kv_u64(&jw, "maxBytes", max_bytes);
    sb_jw_kv_bool(&jw, "downloading", downloading);
    sb_jw_kv_u64(&jw, "pendingCount", st->pending_len + st->active_len);
    sb_jw_kv_str(&jw, "activeVideoId", active_vid);
    sb_jw_kv_u64(&jw, "completedCount", st->completed_in_batch);
    sb_jw_kv_u64(&jw, "totalQueued", st->total_in_batch);
    sb_jw_kv_u64(&jw, "failedCount", st->failed_in_batch);
    sb_jw_kv_str(&jw, "lastError", st->last_error);
    sb_jw_obj_end(&jw);

    free(entries);
    free(cols);
    pthread_mutex_unlock(&st->mu);
    return out->data != NULL;
}

static void emit_snapshot(sb_offline_t *st, sb_buf_t *out_opt) {
    sb_buf_t tmp;
    sb_buf_t *dst = out_opt ? out_opt : &tmp;
    if (!out_opt) sb_buf_init(&tmp);
    if (sb_offline_snapshot_json(st, dst) && st->emit_cb && dst->data &&
        !atomic_load_explicit(&st->shutting_down, memory_order_acquire)) {
        st->emit_cb(dst->data, st->emit_ud);
    }
    if (!out_opt) sb_buf_free(&tmp);
}

static const char *ext_for_mime(const char *mime) {
    if (!mime) return "bin";
    char lower[128];
    size_t i = 0;
    for (; mime[i] && i + 1 < sizeof(lower); i++) {
        lower[i] = (char)tolower((unsigned char)mime[i]);
    }
    lower[i] = '\0';
    if (strstr(lower, "webm")) return "webm";
    if (strstr(lower, "mp4") || strstr(lower, "m4a") || strstr(lower, "aac")) return "m4a";
    if (strstr(lower, "ogg")) return "ogg";
    return "bin";
}

typedef struct {
    sb_offline_t *st;
    uint64_t epoch;
} dl_cancel_ctx_t;

static bool dl_is_cancelled(void *ud) {
    dl_cancel_ctx_t *ctx = ud;
    return atomic_load_explicit(&ctx->st->shutting_down, memory_order_acquire) ||
           atomic_load_explicit(&ctx->st->generation, memory_order_acquire) != ctx->epoch;
}

static bool download_one(sb_offline_t *st, download_job_t *job, uint64_t epoch,
                         offline_track_t *entry_out, char *err_buf, size_t err_cap) {
    const char *vid = job->track.video_id;
    sb_resolved_stream_t resolved;
    memset(&resolved, 0, sizeof(resolved));
    sb_err_t rerr;
    sb_err_clear(&rerr);
    if (!st->streams || !sb_stream_resolve(st->streams, vid, &resolved, &rerr)) {
        snprintf(err_buf, err_cap, "%s", rerr.message[0] ? rerr.message : "stream resolve failed");
        return false;
    }

    if (atomic_load_explicit(&st->generation, memory_order_acquire) != epoch ||
        atomic_load_explicit(&st->shutting_down, memory_order_acquire)) {
        sb_resolved_stream_free(&resolved);
        snprintf(err_buf, err_cap, "cancelled");
        return false;
    }

    const char *ext = ext_for_mime(resolved.mime);
    char file_name[128];
    snprintf(file_name, sizeof(file_name), "%.96s.%s", vid, ext);
    char final_path[SB_PATH_MAX];
    char part_path[SB_PATH_MAX];
    if (snprintf(final_path, sizeof(final_path), "%s/%s", st->tracks_dir, file_name) >= (int)sizeof(final_path) ||
        snprintf(part_path, sizeof(part_path), "%s/%.96s.part", st->tracks_dir, vid) >= (int)sizeof(part_path)) {
        sb_resolved_stream_free(&resolved);
        snprintf(err_buf, err_cap, "offline track path too long");
        return false;
    }

    uint64_t max_bytes = sb_offline_max_bytes(st);
    uint64_t remaining = 0;
    if (max_bytes > 0) {
        pthread_mutex_lock(&st->mu);
        uint64_t cur = total_bytes_locked(st);
        pthread_mutex_unlock(&st->mu);
        if (cur >= max_bytes) {
            sb_resolved_stream_free(&resolved);
            snprintf(err_buf, err_cap, "Offline storage limit reached");
            return false;
        }
        remaining = max_bytes - cur;
    }

    sb_http_hdr_t ua_hdr;
    sb_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.url = resolved.url;
    req.timeout_ms = SB_OFFLINE_DOWNLOAD_TIMEOUT_MS;
    if (resolved.user_agent && resolved.user_agent[0]) {
        ua_hdr.name = "User-Agent";
        ua_hdr.value = resolved.user_agent;
        req.headers = &ua_hdr;
        req.header_count = 1;
    }
    dl_cancel_ctx_t cctx = { st, epoch };
    req.cancel_fn = dl_is_cancelled;
    req.cancel_ud = &cctx;

    sb_http_download_t dl;
    bool ok = sb_http_download_to_file(st->http, &req, part_path, remaining, &dl);
    if (!ok || !dl.ok) {
        (void)unlink(part_path);
        if (dl.limit_exceeded) snprintf(err_buf, err_cap, "Offline storage limit reached");
        else if (dl.cancelled) snprintf(err_buf, err_cap, "cancelled");
        else snprintf(err_buf, err_cap, "http download: %.200s", dl.error[0] ? dl.error : "failed");
        sb_resolved_stream_free(&resolved);
        return false;
    }
    if (dl.status < 200 || dl.status >= 300) {
        (void)unlink(part_path);
        snprintf(err_buf, err_cap, "HTTP %u", dl.status);
        sb_resolved_stream_free(&resolved);
        return false;
    }
    if (dl.written == 0) {
        (void)unlink(part_path);
        snprintf(err_buf, err_cap, "empty audio stream");
        sb_resolved_stream_free(&resolved);
        return false;
    }
    if (dl.has_content_length && dl.written < dl.content_length) {
        (void)unlink(part_path);
        snprintf(err_buf, err_cap, "truncated download (%llu/%llu bytes)",
                 (unsigned long long)dl.written, (unsigned long long)dl.content_length);
        sb_resolved_stream_free(&resolved);
        return false;
    }
    if (rename(part_path, final_path) != 0) {
        (void)unlink(part_path);
        snprintf(err_buf, err_cap, "rename offline file failed");
        sb_resolved_stream_free(&resolved);
        return false;
    }

    sb_resolved_stream_backfill_track(&resolved, &job->track);
    if (st->art && job->track.thumb && job->track.thumb[0] &&
        !atomic_load_explicit(&st->shutting_down, memory_order_acquire)) {
        char art_path[SB_PATH_MAX];
        (void)sb_art_fetch_to_disk(st->art, job->track.thumb, art_path, sizeof(art_path), NULL);
    }

    SB_INFO("offline", "cached offline track %s (%.2f MB, itag=%u, %s)",
            vid, (double)dl.written / (1024.0 * 1024.0), resolved.itag, ext);

    memset(entry_out, 0, sizeof(*entry_out));
    entry_out->track = job->track;
    memset(&job->track, 0, sizeof(job->track));
    entry_out->file_name = xstrdup(file_name);
    entry_out->size_bytes = dl.written;
    entry_out->mime = xstrdup(resolved.mime ? resolved.mime : "");
    entry_out->itag = resolved.itag;
    entry_out->duration_secs = resolved.duration_secs;
    entry_out->has_loudness_db = resolved.has_loudness_db;
    entry_out->loudness_db = resolved.loudness_db;
    entry_out->downloaded_at_ms = sb_now_ms();
    entry_out->pinned_direct = job->direct_pin;
    sb_resolved_stream_free(&resolved);
    return true;
}

static void *worker_thread_fn(void *arg) {
    sb_offline_t *st = arg;
    for (;;) {
        download_job_t job;
        memset(&job, 0, sizeof(job));
        uint64_t epoch = 0;
        bool has_job = false;

        pthread_mutex_lock(&st->mu);
        if (!atomic_load_explicit(&st->shutting_down, memory_order_acquire)) {
            uint64_t max_bytes = sb_offline_max_bytes(st);
            if (max_bytes > 0 && total_bytes_locked(st) >= max_bytes) {
                for (size_t i = 0; i < st->pending_len; i++) job_free(&st->pending[i]);
                st->pending_len = 0;
                snprintf(st->last_error, sizeof(st->last_error), "Offline storage limit reached");
            } else if (st->pending_len > 0) {
                job = st->pending[0];
                if (st->pending_len > 1) {
                    memmove(&st->pending[0], &st->pending[1],
                            (st->pending_len - 1) * sizeof(download_job_t));
                }
                st->pending_len--;
                (void)push_active_locked(st, &job);
                epoch = atomic_load_explicit(&st->generation, memory_order_acquire);
                has_job = true;
            }
        }
        pthread_mutex_unlock(&st->mu);

        if (!has_job) break;

        char vid[64];
        snprintf(vid, sizeof(vid), "%s", job.track.video_id ? job.track.video_id : "");

        offline_track_t entry;
        memset(&entry, 0, sizeof(entry));
        char err_buf[256] = {0};
        bool ok = download_one(st, &job, epoch, &entry, err_buf, sizeof(err_buf));
        job_free(&job);

        uint64_t cur_epoch = atomic_load_explicit(&st->generation, memory_order_acquire);
        pthread_mutex_lock(&st->mu);
        bool was_direct = false;
        (void)remove_active_locked(st, vid, &was_direct);
        if (epoch != cur_epoch || atomic_load_explicit(&st->shutting_down, memory_order_acquire)) {
            if (ok && entry.file_name) {
                char path[SB_PATH_MAX];
                if (snprintf(path, sizeof(path), "%s/%s", st->tracks_dir, entry.file_name) < (int)sizeof(path)) {
                    (void)unlink(path);
                }
            }
            offline_track_free(&entry);
            pthread_mutex_unlock(&st->mu);
            break;
        }
        if (ok) {
            entry.pinned_direct = was_direct;
            if (entry.pinned_direct || is_referenced_by_collection_locked(st, vid)) {
                (void)upsert_track_locked(st, &entry);
                st->completed_in_batch++;
                save_index_locked(st);
            } else {
                if (entry.file_name) {
                    char path[SB_PATH_MAX];
                    if (snprintf(path, sizeof(path), "%s/%s", st->tracks_dir, entry.file_name) < (int)sizeof(path)) {
                        (void)unlink(path);
                    }
                }
                offline_track_free(&entry);
            }
        } else {
            SB_WARN("offline", "offline download failed for %s: %s", vid, err_buf);
            st->failed_in_batch++;
            snprintf(st->last_error, sizeof(st->last_error), "%s", err_buf);
        }
        pthread_mutex_unlock(&st->mu);

        emit_snapshot(st, NULL);
    }

    bool notify_done = false;
    pthread_mutex_lock(&st->mu);
    if (st->active_threads > 0) st->active_threads--;
    if (st->active_threads == 0) {
        notify_done = true;
        pthread_cond_broadcast(&st->threads_cv);
    }
    pthread_mutex_unlock(&st->mu);

    if (notify_done && !atomic_load_explicit(&st->shutting_down, memory_order_acquire)) {
        emit_snapshot(st, NULL);
    }
    return NULL;
}

static void maybe_spawn_workers(sb_offline_t *st) {
    pthread_mutex_lock(&st->mu);
    size_t want = st->pending_len < st->concurrency ? st->pending_len : st->concurrency;
    while (!atomic_load_explicit(&st->shutting_down, memory_order_acquire) &&
           st->active_threads < want) {
        st->active_threads++;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 512 * 1024);
        pthread_t tid;
        if (pthread_create(&tid, &attr, worker_thread_fn, st) != 0) {
            st->active_threads--;
            pthread_attr_destroy(&attr);
            break;
        }
        pthread_attr_destroy(&attr);
    }
    pthread_mutex_unlock(&st->mu);
}

typedef struct {
    sb_offline_t *st;
    char *url;
} warm_art_ctx_t;

static void *warm_art_thread_fn(void *arg) {
    warm_art_ctx_t *ctx = arg;
    sb_offline_t *st = ctx->st;
    if (st->art && ctx->url && ctx->url[0] &&
        !atomic_load_explicit(&st->shutting_down, memory_order_acquire)) {
        char path[SB_PATH_MAX];
        (void)sb_art_fetch_to_disk(st->art, ctx->url, path, sizeof(path), NULL);
    }
    free(ctx->url);
    free(ctx);

    pthread_mutex_lock(&st->mu);
    if (st->active_threads > 0) st->active_threads--;
    if (st->active_threads == 0) pthread_cond_broadcast(&st->threads_cv);
    pthread_mutex_unlock(&st->mu);
    return NULL;
}

static void spawn_warm_art(sb_offline_t *st, const char *thumb) {
    if (!st->art || !thumb || !thumb[0]) return;
    if (atomic_load_explicit(&st->shutting_down, memory_order_acquire)) return;
    warm_art_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return;
    ctx->st = st;
    ctx->url = xstrdup(thumb);
    if (!ctx->url) {
        free(ctx);
        return;
    }

    pthread_mutex_lock(&st->mu);
    st->active_threads++;
    pthread_mutex_unlock(&st->mu);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_t tid;
    if (pthread_create(&tid, &attr, warm_art_thread_fn, ctx) != 0) {
        free(ctx->url);
        free(ctx);
        pthread_mutex_lock(&st->mu);
        if (st->active_threads > 0) st->active_threads--;
        if (st->active_threads == 0) pthread_cond_broadcast(&st->threads_cv);
        pthread_mutex_unlock(&st->mu);
    }
    pthread_attr_destroy(&attr);
}

bool sb_offline_pin_track(sb_offline_t *st, const sb_track_t *track,
                          sb_buf_t *out_snapshot, sb_err_t *err) {
    if (!st || !track || !track->video_id || !track->video_id[0]) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "track missing videoId");
        return false;
    }

    char *thumb = track->thumb ? xstrdup(track->thumb) : NULL;

    pthread_mutex_lock(&st->mu);
    st->last_error[0] = '\0';
    offline_track_t *ex = find_track_locked(st, track->video_id);
    if (ex) {
        ex->pinned_direct = true;
        merge_track_meta(&ex->track, track);
        save_index_locked(st);
    } else {
        download_job_t *pj = find_job_locked(st->pending, st->pending_len, track->video_id);
        download_job_t *aj = find_job_locked(st->active, st->active_len, track->video_id);
        if (pj) {
            pj->direct_pin = true;
            merge_track_meta(&pj->track, track);
        } else if (aj) {
            aj->direct_pin = true;
            merge_track_meta(&aj->track, track);
        } else {
            reset_batch_if_idle_locked(st);
            download_job_t job;
            memset(&job, 0, sizeof(job));
            if (sb_track_clone(track, &job.track)) {
                job.direct_pin = true;
                if (push_pending_locked(st, &job)) {
                    st->total_in_batch++;
                } else {
                    job_free(&job);
                }
            }
        }
    }
    pthread_mutex_unlock(&st->mu);

    spawn_warm_art(st, thumb);
    free(thumb);
    maybe_spawn_workers(st);
    emit_snapshot(st, out_snapshot);
    return true;
}

bool sb_offline_pin_collection(sb_offline_t *st, const sb_offline_collection_t *col,
                               const sb_track_list_t *tracks,
                               sb_buf_t *out_snapshot, sb_err_t *err) {
    if (!st || !col || !col->id || !col->id[0]) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "collection missing id");
        return false;
    }

    sb_offline_collection_t copy;
    if (!collection_clone(col, &copy)) {
        sb_err_set(err, SB_ERR_INTERNAL, "out of memory");
        return false;
    }
    /* Replace track_ids with deduplicated videoIds from tracks. */
    for (size_t i = 0; i < copy.track_id_count; i++) free(copy.track_ids[i]);
    free(copy.track_ids);
    copy.track_ids = NULL;
    copy.track_id_count = 0;
    copy.pinned_at_ms = sb_now_ms();

    sb_track_list_t unique;
    sb_track_list_init(&unique);
    if (tracks && tracks->len > 0) {
        copy.track_ids = calloc(tracks->len, sizeof(char *));
        if (copy.track_ids) {
            for (size_t i = 0; i < tracks->len; i++) {
                const sb_track_t *t = &tracks->items[i];
                if (!t->video_id || !t->video_id[0]) continue;
                bool dup = false;
                for (size_t j = 0; j < copy.track_id_count; j++) {
                    if (strcmp(copy.track_ids[j], t->video_id) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                copy.track_ids[copy.track_id_count++] = xstrdup(t->video_id);
                (void)sb_track_list_push_clone(&unique, t);
            }
        }
    }

    char *thumb = copy.thumb ? xstrdup(copy.thumb) : NULL;

    pthread_mutex_lock(&st->mu);
    st->last_error[0] = '\0';
    reset_batch_if_idle_locked(st);

    for (size_t i = 0; i < unique.len; i++) {
        const sb_track_t *t = &unique.items[i];
        offline_track_t *ex = find_track_locked(st, t->video_id);
        if (ex) {
            merge_track_meta(&ex->track, t);
            continue;
        }
        if (find_job_locked(st->active, st->active_len, t->video_id) ||
            find_job_locked(st->pending, st->pending_len, t->video_id)) {
            continue;
        }
        download_job_t job;
        memset(&job, 0, sizeof(job));
        if (sb_track_clone(t, &job.track)) {
            job.direct_pin = false;
            if (push_pending_locked(st, &job)) {
                st->total_in_batch++;
            } else {
                job_free(&job);
            }
        }
    }
    if (!upsert_collection_locked(st, &copy)) {
        sb_offline_collection_free(&copy);
    }
    save_index_locked(st);
    pthread_mutex_unlock(&st->mu);

    sb_track_list_free(&unique);
    spawn_warm_art(st, thumb);
    free(thumb);
    maybe_spawn_workers(st);
    emit_snapshot(st, out_snapshot);
    return true;
}

bool sb_offline_unpin_track(sb_offline_t *st, const char *video_id,
                            sb_buf_t *out_snapshot, sb_err_t *err) {
    if (!st || !video_id || !video_id[0]) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "missing videoId");
        return false;
    }

    pthread_mutex_lock(&st->mu);
    offline_track_t *ex = find_track_locked(st, video_id);
    if (ex) ex->pinned_direct = false;
    download_job_t *pj = find_job_locked(st->pending, st->pending_len, video_id);
    if (pj) pj->direct_pin = false;
    download_job_t *aj = find_job_locked(st->active, st->active_len, video_id);
    if (aj) aj->direct_pin = false;
    gc_unreferenced_locked(st);
    save_index_locked(st);
    pthread_mutex_unlock(&st->mu);

    emit_snapshot(st, out_snapshot);
    return true;
}

bool sb_offline_unpin_collection(sb_offline_t *st, const char *collection_id,
                                 sb_buf_t *out_snapshot, sb_err_t *err) {
    if (!st || !collection_id || !collection_id[0]) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "missing collectionId");
        return false;
    }

    pthread_mutex_lock(&st->mu);
    for (size_t i = 0; i < st->col_len; i++) {
        if (st->collections[i].id && strcmp(st->collections[i].id, collection_id) == 0) {
            sb_offline_collection_free(&st->collections[i]);
            if (i + 1 < st->col_len) {
                memmove(&st->collections[i], &st->collections[i + 1],
                        (st->col_len - i - 1) * sizeof(sb_offline_collection_t));
            }
            st->col_len--;
            break;
        }
    }
    gc_unreferenced_locked(st);
    save_index_locked(st);
    pthread_mutex_unlock(&st->mu);

    emit_snapshot(st, out_snapshot);
    return true;
}

bool sb_offline_clear_all(sb_offline_t *st, sb_buf_t *out_snapshot, sb_err_t *err) {
    if (!st) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "null offline store");
        return false;
    }

    atomic_fetch_add_explicit(&st->generation, 1, memory_order_acq_rel);

    pthread_mutex_lock(&st->mu);
    for (size_t i = 0; i < st->pending_len; i++) job_free(&st->pending[i]);
    st->pending_len = 0;
    for (size_t i = 0; i < st->active_len; i++) job_free(&st->active[i]);
    st->active_len = 0;
    st->total_in_batch = 0;
    st->completed_in_batch = 0;
    st->failed_in_batch = 0;
    st->last_error[0] = '\0';

    for (size_t i = 0; i < st->track_len; i++) offline_track_free(&st->tracks[i]);
    st->track_len = 0;
    for (size_t i = 0; i < st->col_len; i++) sb_offline_collection_free(&st->collections[i]);
    st->col_len = 0;

    DIR *d = opendir(st->tracks_dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.' &&
                (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0'))) {
                continue;
            }
            char path[SB_PATH_MAX];
            if (snprintf(path, sizeof(path), "%s/%s", st->tracks_dir, de->d_name) < (int)sizeof(path)) {
                (void)unlink(path);
            }
        }
        closedir(d);
    }
    save_index_locked(st);
    pthread_mutex_unlock(&st->mu);

    emit_snapshot(st, out_snapshot);
    return true;
}

bool sb_offline_seed_track_for_test(sb_offline_t *st, const sb_track_t *track,
                                    const char *file_name, uint64_t size_bytes,
                                    const char *mime, uint32_t itag,
                                    bool has_loudness_db, double loudness_db,
                                    bool pinned_direct) {
    if (!st || !track || !file_name) return false;
    offline_track_t e;
    memset(&e, 0, sizeof(e));
    if (!sb_track_clone(track, &e.track)) return false;
    e.file_name = xstrdup(file_name);
    e.size_bytes = size_bytes;
    e.mime = xstrdup(mime ? mime : "");
    e.itag = itag;
    e.duration_secs = track->duration;
    e.has_loudness_db = has_loudness_db;
    e.loudness_db = loudness_db;
    e.downloaded_at_ms = sb_now_ms();
    e.pinned_direct = pinned_direct;

    pthread_mutex_lock(&st->mu);
    bool ok = upsert_track_locked(st, &e);
    if (ok) save_index_locked(st);
    else offline_track_free(&e);
    pthread_mutex_unlock(&st->mu);
    return ok;
}

bool sb_offline_seed_collection_for_test(sb_offline_t *st, const sb_offline_collection_t *col) {
    if (!st || !col) return false;
    sb_offline_collection_t copy;
    if (!collection_clone(col, &copy)) return false;
    pthread_mutex_lock(&st->mu);
    bool ok = upsert_collection_locked(st, &copy);
    if (ok) save_index_locked(st);
    else sb_offline_collection_free(&copy);
    pthread_mutex_unlock(&st->mu);
    return ok;
}
