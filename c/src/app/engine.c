#include "app/engine.h"
#include "app/offline.h"
#include "app/persist.h"
#include "app/queue.h"
#include "audio/player.h"
#include "audio/viz.h"
#include "core/buf.h"
#include "core/json.h"
#include "core/log.h"
#include "core/model.h"
#include "desktop/audio_ctl.h"
#include "desktop/mpris.h"
#include "net/art.h"
#include "net/http.h"
#include "ytm/auth.h"
#include "ytm/ejs.h"
#include "ytm/innertube.h"
#include "ytm/parse.h"
#include "ytm/stream.h"

#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SB_ENGINE_VERSION SB_VERSION "-native"
#define SB_STATE_SAVE_INTERVAL_MS 5000ULL
#define SB_STREAM_HEAL_COOLDOWN_MS 15000ULL
#define SB_PREFETCH_LEAD_SECS 15.0
#define SB_LIBRARY_PAGING_BUDGET_MS 30000ULL
#define SB_COOKIE_ROTATE_INTERVAL_MS (15ULL * 60ULL * 1000ULL)
#define SB_HTTP_SWEEP_INTERVAL_MS 15000ULL
#define LIKE_CACHE_MAX            1024U

/* ---------- Small string helpers ---------- */

static char *xstrdup(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

typedef struct {
    char *vid;
    char *status;
} like_entry_t;

typedef struct {
    like_entry_t *items;
    size_t len;
    size_t cap;
} like_map_t;

static void like_map_clear(like_map_t *m) {
    for (size_t i = 0; i < m->len; i++) {
        free(m->items[i].vid);
        free(m->items[i].status);
    }
    m->len = 0;
}

static void like_map_free(like_map_t *m) {
    like_map_clear(m);
    free(m->items);
    memset(m, 0, sizeof(*m));
}

static const char *like_map_get(const like_map_t *m, const char *vid) {
    if (!vid || !vid[0]) return NULL;
    for (size_t i = 0; i < m->len; i++) {
        if (strcmp(m->items[i].vid, vid) == 0) return m->items[i].status;
    }
    return NULL;
}

static void like_map_set(like_map_t *m, const char *vid, const char *status) {
    if (!vid || !vid[0] || !status || !status[0]) return;
    for (size_t i = 0; i < m->len; i++) {
        if (strcmp(m->items[i].vid, vid) == 0) {
            free(m->items[i].status);
            m->items[i].status = xstrdup(status);
            return;
        }
    }
    if (m->len >= LIKE_CACHE_MAX) {
        /* Evict oldest half to keep like_cache strictly bounded */
        size_t drop = LIKE_CACHE_MAX / 2;
        for (size_t i = 0; i < drop; i++) {
            free(m->items[i].vid);
            free(m->items[i].status);
        }
        memmove(m->items, m->items + drop, (m->len - drop) * sizeof(*m->items));
        m->len -= drop;
    }
    if (m->len == m->cap) {
        size_t ncap = m->cap ? m->cap * 2 : 32;
        like_entry_t *nv = realloc(m->items, ncap * sizeof(*nv));
        if (!nv) return;
        m->items = nv;
        m->cap = ncap;
    }
    m->items[m->len].vid = xstrdup(vid);
    m->items[m->len].status = xstrdup(status);
    m->len++;
}

static void like_map_cache_tracks(like_map_t *m, const sb_track_list_t *tracks) {
    for (size_t i = 0; i < tracks->len; i++) {
        const sb_track_t *t = &tracks->items[i];
        if (t->video_id && t->video_id[0] && t->like_status && t->like_status[0]) {
            like_map_set(m, t->video_id, t->like_status);
        }
    }
}

/* ---------- Cross-thread main-loop dispatch queue ---------- */

typedef enum {
    POST_BROADCAST = 1,
    POST_RPC_OK,
    POST_RPC_ERR,
    POST_MPRIS_START,
    POST_MPRIS_STOP,
    POST_MPRIS_UPDATE,
    POST_PLAYER_WAKE
} post_kind_t;

typedef struct {
    bool playing;
    bool has_track;
    char *video_id;
    char *title;
    char **artists;
    size_t artist_count;
    char *album;
    char *art_url;
    double position_secs;
    double duration_secs;
    uint8_t volume;
    bool can_next;
    bool can_prev;
    char loop_status[16];
    bool shuffle;
} mpris_snap_owned_t;

typedef struct post_node {
    struct post_node *next;
    post_kind_t kind;
    char event[32];
    uint64_t client_id;
    uint64_t req_id;
    char *json_payload;
    size_t json_len;
    sb_err_t err;
    mpris_snap_owned_t mpris;
} post_node_t;

static void post_node_free(post_node_t *n) {
    if (!n) return;
    free(n->json_payload);
    free(n->mpris.video_id);
    free(n->mpris.title);
    for (size_t i = 0; i < n->mpris.artist_count; i++) free(n->mpris.artists[i]);
    free(n->mpris.artists);
    free(n->mpris.album);
    free(n->mpris.art_url);
    free(n);
}

/* ---------- Engine structs ---------- */

typedef struct {
    bool signed_in;
    char name[256];
    char email[256];
    char avatar[1024];
    char delegated_session_id[128];
} account_snap_t;

typedef struct {
    bool track_loaded;
    bool playing;
    bool want_resume_play;
    bool buffering;
    bool ended;
    double position;
    double duration;
    uint64_t at_ms;
    uint8_t volume;
    bool muted;
    sb_repeat_mode_t repeat;
    bool shuffled;
    char audio_itag[32];
    bool offline_playing;
    like_map_t like_cache;
    sb_eq_config_t eq;
    uint64_t last_saved_ms;
    char last_heal_vid[64];
    uint64_t last_heal_ms;
    bool has_prefetched_next;
    size_t prefetched_idx;
    char prefetched_vid[64];
} playback_state_t;

struct sb_engine {
    sb_loop_t *loop;
    sb_server_t *srv;
    sb_paths_t paths;
    sb_tuning_t tuning;
    bool mpris_enabled;

    sb_http_t *http;
    sb_art_t *art;
    sb_auth_t *auth;
    sb_innertube_t innertube;
    sb_ejs_t *ejs;
    sb_stream_resolver_t *streams;
    sb_offline_t *offline;

    /* Owned exclusively by main loop thread */
    sb_mpris_t *mpris;
    sb_viz_analyzer_t viz_analyzer;
    bool viz_sent_zero;
    size_t viz_subscribers;
    uint64_t viz_timer_id;
    uint64_t sweep_timer_id;
    uint64_t rotate_timer_id;

    /* Protected by mu */
    pthread_mutex_t mu;
    sb_engine_status_t status;
    char status_error[256];
    account_snap_t account;
    sb_account_channel_t *channels;
    size_t channel_count;
    sb_start_config_t start_cfg;
    bool start_cfg_received;
    sb_queue_t queue;
    playback_state_t pb;
    sb_player_t *player;
    atomic_bool *signin_cancel;

    /* Main-loop post queue */
    pthread_mutex_t post_mu;
    post_node_t *post_head;
    post_node_t *post_tail;
    atomic_bool player_wake_pending;

    /* Active background workers for clean joinable shutdown */
    atomic_bool shutting_down;
    pthread_mutex_t worker_mu;
    pthread_cond_t worker_cv;
    size_t active_workers;
};

/* ---------- Forward declarations ---------- */

static void post_push(sb_engine_t *eng, post_node_t *node);
static void post_broadcast(sb_engine_t *eng, const char *event, const char *json_str);
static void on_loop_wakeup(sb_loop_t *loop, void *ud);
static bool spawn_worker(sb_engine_t *eng, void (*fn)(sb_engine_t *, void *), void *arg);
static bool engine_resume_or_unpause(sb_engine_t *eng, sb_err_t *err);

static void auto_resume_worker(sb_engine_t *eng, void *arg) {
    (void)arg;
    sb_err_t rerr;
    sb_err_clear(&rerr);
    if (!engine_resume_or_unpause(eng, &rerr)) {
        SB_WARN("engine", "auto-resume playback failed: %s", rerr.message);
    }
}

static void maybe_trigger_auto_resume(sb_engine_t *eng) {
    bool should_resume = false;
    pthread_mutex_lock(&eng->mu);
    if (eng->start_cfg_received && eng->player && eng->pb.want_resume_play) {
        eng->pb.want_resume_play = false;
        if (!eng->start_cfg.start_paused && !eng->pb.playing &&
            eng->queue.has_index && eng->queue.index < eng->queue.items.len) {
            should_resume = true;
        }
    }
    pthread_mutex_unlock(&eng->mu);
    if (should_resume) {
        (void)spawn_worker(eng, auto_resume_worker, NULL);
    }
}
static void on_mpris_cmd(sb_mpris_cmd_t cmd, double arg, void *ud);
static void engine_broadcast_player(sb_engine_t *eng);
static void engine_broadcast_queue(sb_engine_t *eng);
static void engine_save_playback_state(sb_engine_t *eng);
static bool engine_play_index_at(sb_engine_t *eng, size_t idx, double seek_secs, sb_err_t *err);
static bool engine_handle_queue_more(sb_engine_t *eng, size_t *added_out, sb_err_t *err);
static bool engine_advance_queue(sb_engine_t *eng, int delta, sb_err_t *err);

/* ---------- Worker spawning ---------- */

typedef struct {
    sb_engine_t *eng;
    void (*fn)(sb_engine_t *eng, void *arg);
    void *arg;
} worker_wrap_t;

static void *worker_entry(void *raw) {
    worker_wrap_t *w = raw;
    sb_engine_t *eng = w->eng;
    void (*fn)(sb_engine_t *, void *) = w->fn;
    void *arg = w->arg;
    free(w);

    fn(eng, arg);

    pthread_mutex_lock(&eng->worker_mu);
    if (eng->active_workers > 0) eng->active_workers--;
    if (eng->active_workers == 0) pthread_cond_broadcast(&eng->worker_cv);
    pthread_mutex_unlock(&eng->worker_mu);
    return NULL;
}

static bool spawn_worker(sb_engine_t *eng, void (*fn)(sb_engine_t *, void *), void *arg) {
    if (atomic_load_explicit(&eng->shutting_down, memory_order_acquire)) return false;
    worker_wrap_t *w = malloc(sizeof(*w));
    if (!w) return false;
    w->eng = eng;
    w->fn = fn;
    w->arg = arg;

    pthread_mutex_lock(&eng->worker_mu);
    if (atomic_load_explicit(&eng->shutting_down, memory_order_acquire)) {
        pthread_mutex_unlock(&eng->worker_mu);
        free(w);
        return false;
    }
    eng->active_workers++;
    pthread_mutex_unlock(&eng->worker_mu);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t tid;
    if (pthread_create(&tid, &attr, worker_entry, w) != 0) {
        free(w);
        pthread_mutex_lock(&eng->worker_mu);
        if (eng->active_workers > 0) eng->active_workers--;
        if (eng->active_workers == 0) pthread_cond_broadcast(&eng->worker_cv);
        pthread_mutex_unlock(&eng->worker_mu);
        pthread_attr_destroy(&attr);
        return false;
    }
    pthread_attr_destroy(&attr);
    return true;
}

/* ---------- Post queue helpers ---------- */

static void post_push(sb_engine_t *eng, post_node_t *node) {
    pthread_mutex_lock(&eng->post_mu);
    node->next = NULL;
    if (eng->post_tail) {
        eng->post_tail->next = node;
        eng->post_tail = node;
    } else {
        eng->post_head = eng->post_tail = node;
    }
    pthread_mutex_unlock(&eng->post_mu);
    sb_loop_wakeup(eng->loop);
}

static void post_broadcast(sb_engine_t *eng, const char *event, const char *json_str) {
    if (atomic_load_explicit(&eng->shutting_down, memory_order_acquire)) return;
    post_node_t *n = calloc(1, sizeof(*n));
    if (!n) return;
    n->kind = POST_BROADCAST;
    snprintf(n->event, sizeof(n->event), "%s", event ? event : "");
    n->json_payload = xstrdup(json_str ? json_str : "{}");
    n->json_len = n->json_payload ? strlen(n->json_payload) : 0;
    post_push(eng, n);
}

static void post_rpc_ok(sb_engine_t *eng, uint64_t client_id, uint64_t req_id,
                        const char *json_str, size_t len) {
    post_node_t *n = calloc(1, sizeof(*n));
    if (!n) return;
    n->kind = POST_RPC_OK;
    n->client_id = client_id;
    n->req_id = req_id;
    if (json_str && len > 0) {
        n->json_payload = malloc(len + 1);
        if (n->json_payload) {
            memcpy(n->json_payload, json_str, len);
            n->json_payload[len] = '\0';
            n->json_len = len;
        }
    }
    post_push(eng, n);
}

static void post_rpc_err(sb_engine_t *eng, uint64_t client_id, uint64_t req_id,
                         const sb_err_t *err) {
    post_node_t *n = calloc(1, sizeof(*n));
    if (!n) return;
    n->kind = POST_RPC_ERR;
    n->client_id = client_id;
    n->req_id = req_id;
    if (err) n->err = *err;
    else sb_err_set(&n->err, SB_ERR_INTERNAL, "internal error");
    post_push(eng, n);
}

static void on_offline_emit(const char *snapshot_json, void *ud) {
    sb_engine_t *eng = ud;
    post_broadcast(eng, "offline", snapshot_json);
}

static void on_player_wake(void *ud) {
    sb_engine_t *eng = ud;
    if (!atomic_exchange_explicit(&eng->player_wake_pending, true, memory_order_acq_rel)) {
        sb_loop_wakeup(eng->loop);
    }
}

/* ---------- Protocol argument validators (exact parity with protocol.rs) ---------- */

static const char *trim_copy(const char *s, char *out, size_t cap, size_t *out_len) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        len--;
    }
    if (len >= cap) return NULL;
    memcpy(out, s, len);
    out[len] = '\0';
    if (out_len) *out_len = len;
    return out;
}

static bool req_str(const sb_json_t *obj, const char *key, size_t max_len,
                    char *out, size_t out_cap, sb_err_t *err) {
    const char *raw = NULL;
    if (!obj || !sb_json_as_str(sb_json_obj_get(obj, key), &raw, NULL) || !raw) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
        return false;
    }
    size_t len = 0;
    if (!trim_copy(raw, out, out_cap, &len) || len == 0 || len > max_len) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
        return false;
    }
    return true;
}

static bool opt_str(const sb_json_t *obj, const char *key, size_t max_len,
                    char *out, size_t out_cap, bool *present, sb_err_t *err) {
    if (present) *present = false;
    if (out && out_cap) out[0] = '\0';
    if (!obj) return true;
    const sb_json_t *v = sb_json_obj_get(obj, key);
    if (!v || v->type == SB_JSON_NULL) return true;
    const char *raw = NULL;
    if (!sb_json_as_str(v, &raw, NULL) || !raw) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
        return false;
    }
    size_t len = 0;
    if (!trim_copy(raw, out, out_cap, &len) || len > max_len) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
        return false;
    }
    if (len > 0 && present) *present = true;
    return true;
}

static bool validate_id_str(const char *s, size_t min_len, size_t max_len,
                            const char *field, sb_err_t *err) {
    size_t len = strlen(s);
    if (len < min_len || len > max_len) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "%s", field);
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '_' && c != '-') {
            sb_err_set(err, SB_ERR_BAD_ARGS, "%s", field);
            return false;
        }
    }
    return true;
}

static bool req_id(const sb_json_t *obj, const char *key, size_t min_len, size_t max_len,
                   char *out, size_t out_cap, sb_err_t *err) {
    if (!req_str(obj, key, max_len, out, out_cap, err)) return false;
    return validate_id_str(out, min_len, max_len, key, err);
}

static bool opt_id(const sb_json_t *obj, const char *key, size_t min_len, size_t max_len,
                   char *out, size_t out_cap, bool *present, sb_err_t *err) {
    bool has = false;
    if (!opt_str(obj, key, max_len, out, out_cap, &has, err)) return false;
    if (present) *present = has;
    if (!has) return true;
    return validate_id_str(out, min_len, max_len, key, err);
}

static bool req_bool(const sb_json_t *obj, const char *key, bool *out, sb_err_t *err) {
    if (!obj || !sb_json_as_bool(sb_json_obj_get(obj, key), out)) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
        return false;
    }
    return true;
}

static bool opt_bool(const sb_json_t *obj, const char *key, bool def, bool *out, sb_err_t *err) {
    *out = def;
    if (!obj) return true;
    const sb_json_t *v = sb_json_obj_get(obj, key);
    if (!v || v->type == SB_JSON_NULL) return true;
    if (!sb_json_as_bool(v, out)) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
        return false;
    }
    return true;
}

static bool req_usize(const sb_json_t *obj, const char *key, size_t max_val,
                      size_t *out, sb_err_t *err) {
    if (!obj) { sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key); return false; }
    const sb_json_t *v = sb_json_obj_get(obj, key);
    int64_t iv = -1;
    double dv = 0.0;
    if (sb_json_as_i64(v, &iv)) {
        if (iv < 0 || (uint64_t)iv > (uint64_t)max_val) {
            sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
            return false;
        }
        *out = (size_t)iv;
        return true;
    }
    if (sb_json_as_f64(v, &dv) && isfinite(dv) && dv >= 0.0 && dv <= (double)max_val) {
        *out = (size_t)dv;
        return true;
    }
    sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
    return false;
}

static bool req_f64(const sb_json_t *obj, const char *key, double lo, double hi,
                    double *out, sb_err_t *err) {
    double d = 0.0;
    if (!obj || !sb_json_as_f64(sb_json_obj_get(obj, key), &d) || !isfinite(d) || d < lo || d > hi) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "%s", key);
        return false;
    }
    *out = d;
    return true;
}

static bool validate_sink(const sb_json_t *obj, char *out, size_t out_cap, sb_err_t *err) {
    if (!req_str(obj, "sink", 256, out, out_cap, err)) return false;
    for (size_t i = 0; out[i]; i++) {
        unsigned char c = (unsigned char)out[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-' && c != ':') {
            sb_err_set(err, SB_ERR_BAD_ARGS, "invalid sink name");
            return false;
        }
    }
    return true;
}

/* ---------- Art rewriting helper ---------- */

static void rewrite_json_buf_art(sb_engine_t *eng, sb_buf_t *json_buf) {
    if (!eng->art || !json_buf || !json_buf->data || json_buf->len == 0) return;
    sb_arena_t arena;
    sb_arena_init(&arena, 16384);
    sb_json_t *root = sb_json_parse(&arena, json_buf->data, json_buf->len, NULL, 0);
    if (root) {
        sb_art_rewrite_json(eng->art, &arena, root);
        sb_buf_t out;
        sb_buf_init(&out);
        sb_jw_t jw;
        sb_jw_init(&jw, &out, false);
        sb_jw_value(&jw, root);
        if (out.data) {
            sb_buf_free(json_buf);
            *json_buf = out;
        } else {
            sb_buf_free(&out);
        }
    }
    sb_arena_free(&arena);
}

/* ---------- Formatting snapshots (exact parity with engine/mod.rs) ---------- */

static void write_engine_snap_locked(const sb_engine_t *eng, sb_jw_t *jw) {
    sb_jw_obj_begin(jw);
    sb_jw_kv_str(jw, "status", sb_engine_status_str(eng->status));
    sb_jw_kv_str(jw, "error", eng->status_error);
    sb_jw_kv_u64(jw, "pid", (uint64_t)getpid());
    sb_jw_kv_str(jw, "version", SB_ENGINE_VERSION);
    sb_jw_kv_str(jw, "artBaseUrl", eng->art ? sb_art_base_url(eng->art) : "");
    sb_jw_obj_end(jw);
}

static void write_account_snap_locked(const sb_engine_t *eng, sb_jw_t *jw) {
    sb_jw_obj_begin(jw);
    sb_jw_kv_bool(jw, "signedIn", eng->account.signed_in);
    sb_jw_kv_str(jw, "name", eng->account.name);
    sb_jw_kv_str(jw, "email", eng->account.email);
    sb_jw_kv_str(jw, "avatar", eng->account.avatar);
    sb_jw_kv_str(jw, "delegatedSessionId", eng->account.delegated_session_id);
    sb_jw_obj_end(jw);
}

static void write_channels_locked(const sb_engine_t *eng, sb_jw_t *jw) {
    sb_jw_arr_begin(jw);
    for (size_t i = 0; i < eng->channel_count; i++) {
        sb_channel_write_json(jw, &eng->channels[i]);
    }
    sb_jw_arr_end(jw);
}

static void format_player_locked(const sb_engine_t *eng, sb_buf_t *out,
                                 mpris_snap_owned_t *mpris_out) {
    const sb_queue_t *q = &eng->queue;
    const playback_state_t *pb = &eng->pb;
    const sb_track_t *cur = sb_queue_current_track(q);

    const char *video_id = (cur && cur->video_id) ? cur->video_id : "";
    const char *title = (cur && cur->title) ? cur->title : "";
    const char *raw_thumb = (cur && cur->thumb) ? cur->thumb : "";

    sb_buf_t artist_str;
    sb_buf_init(&artist_str);
    if (cur) sb_track_format_artists(cur, &artist_str);

    sb_buf_t thumb;
    sb_buf_init(&thumb);
    if (raw_thumb[0]) {
        sb_buf_t sized;
        sb_buf_init(&sized);
        sb_parse_sized_image(raw_thumb, 544, &sized);
        const char *src = (sized.data && sized.len) ? sized.data : raw_thumb;
        if (!eng->art || !sb_art_proxy_url(eng->art, src, &thumb) || !thumb.data) {
            sb_buf_clear(&thumb);
            sb_buf_append_str(&thumb, src);
        }
        sb_buf_free(&sized);
    }

    double duration = pb->duration > 0.0 ? pb->duration : (cur ? cur->duration : 0.0);
    const char *like = like_map_get(&pb->like_cache, video_id);
    if (!like) like = "INDIFFERENT";

    const char *state = !video_id[0]   ? "idle"
                      : pb->buffering  ? "buffering"
                      : pb->playing    ? "playing"
                      : pb->ended      ? "ended"
                                       : "paused";

    bool can_next = q->items.len > 0 &&
                    ((q->has_index && q->index + 1 < q->items.len) || pb->repeat == SB_REPEAT_ALL);
    bool can_prev = q->items.len > 0 &&
                    ((q->has_index && q->index > 0) || pb->position > 3.0);

    if (mpris_out) {
        memset(mpris_out, 0, sizeof(*mpris_out));
        mpris_out->playing = pb->playing;
        mpris_out->has_track = video_id[0] != '\0';
        mpris_out->video_id = xstrdup(video_id);
        mpris_out->title = xstrdup(title);
        if (cur && cur->artist_count > 0) {
            mpris_out->artists = calloc(cur->artist_count, sizeof(char *));
            if (mpris_out->artists) {
                for (size_t i = 0; i < cur->artist_count; i++) {
                    mpris_out->artists[i] = xstrdup(cur->artists[i].name ? cur->artists[i].name : "");
                }
                mpris_out->artist_count = cur->artist_count;
            }
        }
        mpris_out->album = xstrdup((cur && cur->has_album && cur->album.name) ? cur->album.name : "");
        mpris_out->art_url = xstrdup(thumb.data ? thumb.data : "");
        mpris_out->position_secs = pb->position;
        mpris_out->duration_secs = duration;
        mpris_out->volume = pb->volume;
        mpris_out->can_next = can_next;
        mpris_out->can_prev = can_prev;
        const char *ls = pb->repeat == SB_REPEAT_ALL ? "Playlist"
                       : pb->repeat == SB_REPEAT_ONE ? "Track"
                                                     : "None";
        snprintf(mpris_out->loop_status, sizeof(mpris_out->loop_status), "%s", ls);
        mpris_out->shuffle = pb->shuffled;
    }

    sb_jw_t jw;
    sb_jw_init(&jw, out, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "state", state);
    sb_jw_kv_str(&jw, "videoId", video_id);
    sb_jw_kv_str(&jw, "title", title);
    sb_jw_kv_str(&jw, "artist", artist_str.data ? artist_str.data : "");
    sb_jw_key(&jw, "artists");
    sb_jw_arr_begin(&jw);
    if (cur) {
        for (size_t i = 0; i < cur->artist_count; i++) {
            sb_jw_obj_begin(&jw);
            sb_jw_kv_str(&jw, "name", cur->artists[i].name ? cur->artists[i].name : "");
            sb_jw_key(&jw, "id");
            if (cur->artists[i].id && cur->artists[i].id[0]) sb_jw_str(&jw, cur->artists[i].id);
            else sb_jw_null(&jw);
            sb_jw_obj_end(&jw);
        }
    }
    sb_jw_arr_end(&jw);
    sb_jw_key(&jw, "album");
    if (cur && cur->has_album) {
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "name", cur->album.name ? cur->album.name : "");
        sb_jw_key(&jw, "id");
        if (cur->album.id && cur->album.id[0]) sb_jw_str(&jw, cur->album.id);
        else sb_jw_null(&jw);
        sb_jw_obj_end(&jw);
    } else {
        sb_jw_null(&jw);
    }
    sb_jw_kv_str(&jw, "thumb", thumb.data ? thumb.data : "");
    sb_jw_kv_f64(&jw, "position", isfinite(pb->position) ? pb->position : 0.0);
    sb_jw_kv_f64(&jw, "duration", isfinite(duration) ? duration : 0.0);
    sb_jw_kv_u64(&jw, "at", pb->at_ms);
    sb_jw_kv_bool(&jw, "playing", pb->playing);
    sb_jw_kv_bool(&jw, "buffering", pb->buffering);
    sb_jw_kv_bool(&jw, "ended", pb->ended);
    sb_jw_kv_u64(&jw, "volume", pb->volume);
    sb_jw_kv_bool(&jw, "muted", pb->muted);
    sb_jw_kv_str(&jw, "repeat", sb_repeat_mode_str(pb->repeat));
    sb_jw_kv_bool(&jw, "shuffle", pb->shuffled);
    sb_jw_kv_str(&jw, "like", like);
    sb_jw_kv_str(&jw, "audioItag", pb->audio_itag);
    sb_jw_kv_bool(&jw, "offline", pb->offline_playing);
    sb_jw_kv_i64(&jw, "index", sb_queue_json_index(q));
    sb_jw_kv_u64(&jw, "queueLength", q->items.len);
    sb_jw_kv_bool(&jw, "canNext", can_next);
    sb_jw_kv_bool(&jw, "canPrev", can_prev);
    sb_jw_obj_end(&jw);

    sb_buf_free(&artist_str);
    sb_buf_free(&thumb);
}

static void format_queue_locked(sb_engine_t *eng, sb_buf_t *out) {
    sb_jw_t jw;
    sb_jw_init(&jw, out, false);
    sb_jw_obj_begin(&jw);
    sb_jw_key(&jw, "items");
    sb_jw_arr_begin(&jw);
    for (size_t i = 0; i < eng->queue.items.len; i++) {
        sb_track_write_json(&jw, &eng->queue.items.items[i]);
    }
    sb_jw_arr_end(&jw);
    sb_jw_key(&jw, "automix");
    sb_jw_arr_begin(&jw);
    sb_jw_arr_end(&jw);
    sb_jw_kv_i64(&jw, "index", sb_queue_json_index(&eng->queue));
    sb_jw_kv_bool(&jw, "more", eng->queue.continuation && eng->queue.continuation[0] != '\0');
    sb_jw_kv_u64(&jw, "version", eng->queue.version);
    sb_jw_obj_end(&jw);

    rewrite_json_buf_art(eng, out);
}

static void engine_set_status(sb_engine_t *eng, sb_engine_status_t st) {
    sb_buf_t snap;
    sb_buf_init(&snap);
    sb_jw_t jw;
    sb_jw_init(&jw, &snap, false);

    pthread_mutex_lock(&eng->mu);
    eng->status = st;
    eng->status_error[0] = '\0';
    write_engine_snap_locked(eng, &jw);
    pthread_mutex_unlock(&eng->mu);

    post_broadcast(eng, "engine", snap.data ? snap.data : "{}");
    sb_buf_free(&snap);
}

static void engine_broadcast_player(sb_engine_t *eng) {
    sb_buf_t pjson;
    sb_buf_init(&pjson);
    post_node_t *mnode = NULL;
    if (eng->mpris_enabled) {
        mnode = calloc(1, sizeof(*mnode));
        if (mnode) mnode->kind = POST_MPRIS_UPDATE;
    }

    pthread_mutex_lock(&eng->mu);
    format_player_locked(eng, &pjson, mnode ? &mnode->mpris : NULL);
    pthread_mutex_unlock(&eng->mu);

    post_broadcast(eng, "player", pjson.data ? pjson.data : "{}");
    sb_buf_free(&pjson);
    if (mnode) post_push(eng, mnode);
}

static void engine_broadcast_queue(sb_engine_t *eng) {
    sb_buf_t qjson;
    sb_buf_init(&qjson);
    pthread_mutex_lock(&eng->mu);
    format_queue_locked(eng, &qjson);
    pthread_mutex_unlock(&eng->mu);
    post_broadcast(eng, "queue", qjson.data ? qjson.data : "{}");
    sb_buf_free(&qjson);
}

static void engine_invalidate_prefetch(sb_engine_t *eng) {
    pthread_mutex_lock(&eng->mu);
    eng->pb.has_prefetched_next = false;
    eng->pb.prefetched_vid[0] = '\0';
    sb_player_t *p = eng->player;
    pthread_mutex_unlock(&eng->mu);
    if (p) (void)sb_player_clear_prefetch(p);
}

static void engine_broadcast_queue_changed(sb_engine_t *eng) {
    engine_invalidate_prefetch(eng);
    engine_broadcast_queue(eng);
    engine_broadcast_player(eng);
}

/* ---------- Account & persistence helpers ---------- */

static void build_account_key_locked(const sb_engine_t *eng, char *out, size_t cap) {
    snprintf(out, cap, "%s:%s",
             eng->account.signed_in ? "true" : "false",
             eng->account.delegated_session_id);
}

static void engine_save_playback_state(sb_engine_t *eng) {
    sb_persisted_state_t ps;
    sb_persisted_state_init(&ps);

    pthread_mutex_lock(&eng->mu);
    build_account_key_locked(eng, ps.account_key, sizeof(ps.account_key));
    (void)sb_track_list_clone(&eng->queue.items, &ps.queue);
    ps.has_index = eng->queue.has_index;
    ps.index = eng->queue.index;
    ps.continuation = eng->queue.continuation ? xstrdup(eng->queue.continuation) : NULL;
    ps.position = eng->pb.position;
    ps.duration = eng->pb.duration;
    ps.playing = eng->pb.playing;
    ps.volume = eng->pb.volume;
    ps.muted = eng->pb.muted;
    ps.repeat = eng->pb.repeat;
    ps.shuffled = eng->pb.shuffled;
    ps.eq = eng->pb.eq;
    ps.saved_at_ms = sb_now_ms();
    eng->pb.last_saved_ms = ps.saved_at_ms;
    pthread_mutex_unlock(&eng->mu);

    (void)sb_persist_save(eng->paths.data_dir, &ps);
    sb_persisted_state_free(&ps);
}

static void engine_restore_playback_state(sb_engine_t *eng) {
    char key[256];
    pthread_mutex_lock(&eng->mu);
    build_account_key_locked(eng, key, sizeof(key));
    pthread_mutex_unlock(&eng->mu);

    sb_persisted_state_t ps;
    if (!sb_persist_load(eng->paths.data_dir, key, &ps)) {
        return;
    }

    pthread_mutex_lock(&eng->mu);
    sb_track_list_free(&eng->queue.items);
    eng->queue.items = ps.queue;
    sb_track_list_init(&ps.queue);
    eng->queue.has_index = ps.has_index;
    eng->queue.index = ps.index;
    free(eng->queue.continuation);
    eng->queue.continuation = ps.continuation;
    ps.continuation = NULL;
    eng->queue.version++;

    eng->pb.track_loaded = false;
    eng->pb.playing = false;
    eng->pb.want_resume_play = ps.playing;
    eng->pb.buffering = false;
    eng->pb.ended = false;
    eng->pb.position = ps.position;
    eng->pb.duration = ps.duration;
    eng->pb.at_ms = sb_now_ms();
    if (!eng->start_cfg.has_start_volume) {
        eng->pb.volume = ps.volume;
    }
    eng->pb.muted = ps.muted;
    eng->pb.repeat = ps.repeat;
    eng->pb.shuffled = ps.shuffled;
    eng->pb.eq = ps.eq;
    like_map_cache_tracks(&eng->pb.like_cache, &eng->queue.items);
    pthread_mutex_unlock(&eng->mu);

    sb_persisted_state_free(&ps);
}

static void engine_sync_player_settings(sb_engine_t *eng) {
    pthread_mutex_lock(&eng->mu);
    sb_player_t *p = eng->player;
    uint8_t vol = eng->pb.volume;
    bool muted = eng->pb.muted;
    sb_eq_config_t eq = eng->pb.eq;
    bool norm = eng->start_cfg.normalize_loudness;
    uint8_t xfade = eng->start_cfg.crossfade_secs > 12 ? 12 : eng->start_cfg.crossfade_secs;
    bool trim = eng->start_cfg.trim_silence;
    pthread_mutex_unlock(&eng->mu);

    if (!p) return;
    (void)sb_player_set_volume(p, vol);
    (void)sb_player_set_muted(p, muted);
    (void)sb_player_set_eq(p, &eq);
    (void)sb_player_set_normalize_loudness(p, norm);
    (void)sb_player_set_crossfade(p, xfade);
    (void)sb_player_set_trim_silence(p, trim);
}

static void store_and_emit_channels(sb_engine_t *eng, sb_account_channel_t *list, size_t count,
                                    const char *active_page) {
    for (size_t i = 0; i < count; i++) {
        list[i].selected = (list[i].page_id && active_page && strcmp(list[i].page_id, active_page) == 0);
        if (eng->art && list[i].avatar && list[i].avatar[0]) {
            sb_buf_t proxied;
            sb_buf_init(&proxied);
            if (sb_art_proxy_url(eng->art, list[i].avatar, &proxied) && proxied.data) {
                free(list[i].avatar);
                list[i].avatar = proxied.data;
            } else {
                sb_buf_free(&proxied);
            }
        }
    }

    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, false);

    pthread_mutex_lock(&eng->mu);
    for (size_t i = 0; i < eng->channel_count; i++) sb_channel_free(&eng->channels[i]);
    free(eng->channels);
    eng->channels = list;
    eng->channel_count = count;
    write_channels_locked(eng, &jw);
    pthread_mutex_unlock(&eng->mu);

    post_broadcast(eng, "channels", out.data ? out.data : "[]");
    sb_buf_free(&out);
}

static void refresh_account_from_store(sb_engine_t *eng, bool adopt_default) {
    if (!sb_auth_is_signed_in(eng->auth)) {
        sb_buf_t out;
        sb_buf_init(&out);
        sb_jw_t jw;
        sb_jw_init(&jw, &out, false);

        pthread_mutex_lock(&eng->mu);
        memset(&eng->account, 0, sizeof(eng->account));
        for (size_t i = 0; i < eng->channel_count; i++) sb_channel_free(&eng->channels[i]);
        free(eng->channels);
        eng->channels = NULL;
        eng->channel_count = 0;
        write_account_snap_locked(eng, &jw);
        pthread_mutex_unlock(&eng->mu);

        post_broadcast(eng, "account", out.data ? out.data : "{}");
        post_broadcast(eng, "channels", "[]");
        sb_buf_free(&out);
        return;
    }

    char *pid = sb_auth_get_page_id(eng->auth);
    char active_page[128];
    snprintf(active_page, sizeof(active_page), "%s", pid ? pid : "");
    free(pid);

    sb_arena_t arena;
    sb_arena_init(&arena, 16384);
    sb_json_t *sw = NULL;
    sb_err_t ierr;
    sb_err_clear(&ierr);
    if (sb_innertube_get_account_switcher(&eng->innertube, 10, &arena, &sw, &ierr) && sw) {
        sb_account_channel_t *list = NULL;
        size_t count = sb_parse_account_channels(sw, &list);
        if (adopt_default && active_page[0] == '\0') {
            for (size_t i = 0; i < count; i++) {
                if (list[i].selected && list[i].page_id && list[i].page_id[0]) {
                    snprintf(active_page, sizeof(active_page), "%s", list[i].page_id);
                    (void)sb_auth_set_page_id(eng->auth, active_page, NULL);
                    break;
                }
            }
        }
        store_and_emit_channels(eng, list, count, active_page);
    }
    sb_arena_free(&arena);

    account_snap_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.signed_in = true;
    snprintf(snap.delegated_session_id, sizeof(snap.delegated_session_id), "%s", active_page);

    sb_arena_init(&arena, 16384);
    sb_json_t *menu = NULL;
    if (sb_innertube_call(&eng->innertube, "account/account_menu", "{}", 10, &arena, &menu, &ierr) && menu) {
        sb_buf_t info_json;
        sb_buf_init(&info_json);
        if (sb_parse_account_info(menu, &info_json) && info_json.data) {
            sb_arena_t ia;
            sb_arena_init(&ia, 4096);
            sb_json_t *iv = sb_json_parse(&ia, info_json.data, info_json.len, NULL, 0);
            if (iv) {
                snprintf(snap.name, sizeof(snap.name), "%s", sb_json_str(sb_json_obj_get(iv, "name"), ""));
                snprintf(snap.email, sizeof(snap.email), "%s", sb_json_str(sb_json_obj_get(iv, "email"), ""));
                const char *av = sb_json_str(sb_json_obj_get(iv, "avatar"), "");
                if (av[0]) {
                    sb_buf_t proxied;
                    sb_buf_init(&proxied);
                    if (eng->art && sb_art_proxy_url(eng->art, av, &proxied) && proxied.data) {
                        snprintf(snap.avatar, sizeof(snap.avatar), "%s", proxied.data);
                    } else {
                        snprintf(snap.avatar, sizeof(snap.avatar), "%s", av);
                    }
                    sb_buf_free(&proxied);
                }
            }
            sb_arena_free(&ia);
        }
        sb_buf_free(&info_json);
    }
    sb_arena_free(&arena);

    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, false);

    pthread_mutex_lock(&eng->mu);
    eng->account = snap;
    write_account_snap_locked(eng, &jw);
    pthread_mutex_unlock(&eng->mu);

    post_broadcast(eng, "account", out.data ? out.data : "{}");
    sb_buf_free(&out);
}

static void reset_after_account_change(sb_engine_t *eng) {
    sb_stream_resolver_clear_cache(eng->streams);
    sb_persist_clear(eng->paths.data_dir);

    pthread_mutex_lock(&eng->mu);
    sb_player_t *p = eng->player;
    eng->pb.track_loaded = false;
    eng->pb.playing = false;
    eng->pb.want_resume_play = false;
    eng->pb.buffering = false;
    eng->pb.position = 0.0;
    eng->pb.duration = 0.0;
    like_map_clear(&eng->pb.like_cache);
    sb_queue_clear(&eng->queue);
    pthread_mutex_unlock(&eng->mu);

    if (p) (void)sb_player_stop(p);
    refresh_account_from_store(eng, false);
    engine_broadcast_queue(eng);
    engine_broadcast_player(eng);
}

/* ---------- Engine lifecycle: start / stop ---------- */

static bool engine_start(sb_engine_t *eng, sb_buf_t *snap_out, sb_err_t *err) {
    pthread_mutex_lock(&eng->mu);
    if (eng->player != NULL) {
        if (snap_out) {
            sb_jw_t jw;
            sb_jw_init(&jw, snap_out, false);
            write_engine_snap_locked(eng, &jw);
        }
        pthread_mutex_unlock(&eng->mu);
        return true;
    }
    pthread_mutex_unlock(&eng->mu);

    engine_set_status(eng, SB_ENGINE_STARTING);

    sb_player_t *player = sb_player_spawn(eng->http, on_player_wake, eng, err);
    if (!player) {
        engine_set_status(eng, SB_ENGINE_ERROR);
        return false;
    }

    pthread_mutex_lock(&eng->mu);
    if (eng->player != NULL) {
        pthread_mutex_unlock(&eng->mu);
        sb_player_shutdown(player);
    } else {
        eng->player = player;
        pthread_mutex_unlock(&eng->mu);
    }

    if (eng->mpris_enabled) {
        post_node_t *m = calloc(1, sizeof(*m));
        if (m) {
            m->kind = POST_MPRIS_START;
            post_push(eng, m);
        }
    }

    refresh_account_from_store(eng, false);
    engine_restore_playback_state(eng);
    engine_sync_player_settings(eng);
    engine_set_status(eng, SB_ENGINE_READY);
    engine_broadcast_player(eng);
    engine_broadcast_queue(eng);
    maybe_trigger_auto_resume(eng);

    if (snap_out) {
        sb_jw_t jw;
        sb_jw_init(&jw, snap_out, false);
        pthread_mutex_lock(&eng->mu);
        write_engine_snap_locked(eng, &jw);
        pthread_mutex_unlock(&eng->mu);
    }

    SB_INFO("engine", "native Swampbox C11 engine ready (PipeWire + Opus/AAC + MPRIS2)");
    return true;
}

void sb_engine_stop_sync(sb_engine_t *eng) {
    if (!eng) return;

    pthread_mutex_lock(&eng->mu);
    bool had_player = (eng->player != NULL);
    pthread_mutex_unlock(&eng->mu);

    if (had_player) {
        engine_save_playback_state(eng);
    }

    pthread_mutex_lock(&eng->mu);
    sb_player_t *player = eng->player;
    eng->player = NULL;
    if (eng->signin_cancel) {
        atomic_store_explicit(eng->signin_cancel, true, memory_order_release);
    }
    eng->pb.playing = false;
    eng->pb.buffering = false;
    pthread_mutex_unlock(&eng->mu);

    if (player) {
        sb_player_shutdown(player);
    }

    if (!atomic_load_explicit(&eng->shutting_down, memory_order_acquire)) {
        post_node_t *m = calloc(1, sizeof(*m));
        if (m) {
            m->kind = POST_MPRIS_STOP;
            post_push(eng, m);
        }
        engine_set_status(eng, SB_ENGINE_STOPPED);
    }
}

/* ---------- Playback, stream resolution, prefetch, & background tasks ---------- */

static bool resolve_playable(sb_engine_t *eng, const char *video_id,
                             sb_resolved_stream_t *out, bool *is_offline, sb_err_t *err) {
    if (sb_offline_get_playable(eng->offline, video_id, out)) {
        if (is_offline) *is_offline = true;
        return true;
    }
    if (is_offline) *is_offline = false;
    return sb_stream_resolve(eng->streams, video_id, out, err);
}

static void worker_prewarm(sb_engine_t *eng, void *arg) {
    char *vid = arg;
    if (!atomic_load_explicit(&eng->shutting_down, memory_order_acquire) &&
        !sb_offline_is_cached(eng->offline, vid)) {
        sb_resolved_stream_t rs;
        memset(&rs, 0, sizeof(rs));
        sb_err_t err;
        if (sb_stream_resolve(eng->streams, vid, &rs, &err)) {
            sb_resolved_stream_free(&rs);
        }
    }
    free(vid);
}

static void worker_like_refresh(sb_engine_t *eng, void *arg) {
    char *vid = arg;
    pthread_mutex_lock(&eng->mu);
    bool skip = !eng->account.signed_in || like_map_get(&eng->pb.like_cache, vid) != NULL;
    pthread_mutex_unlock(&eng->mu);
    if (skip) {
        free(vid);
        return;
    }

    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "videoId", vid);
    sb_jw_kv_bool(&jw, "isAudioOnly", true);
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 16384);
    sb_json_t *data = NULL;
    sb_err_t err;
    if (sb_innertube_call(&eng->innertube, "next", body.data, 10, &arena, &data, &err) && data) {
        sb_watch_info_t w;
        sb_parse_watch_info(data, &w);
        const char *status = NULL;
        for (size_t i = 0; i < w.queue.len; i++) {
            if (w.queue.items[i].video_id && strcmp(w.queue.items[i].video_id, vid) == 0 &&
                w.queue.items[i].like_status && w.queue.items[i].like_status[0]) {
                status = w.queue.items[i].like_status;
                break;
            }
        }
        if (!status && w.like_status && w.like_status[0]) status = w.like_status;

        bool is_cur = false;
        pthread_mutex_lock(&eng->mu);
        like_map_cache_tracks(&eng->pb.like_cache, &w.queue);
        if (status) {
            like_map_set(&eng->pb.like_cache, vid, status);
            const char *cur = sb_queue_current_video_id(&eng->queue);
            is_cur = (cur && strcmp(cur, vid) == 0);
        }
        pthread_mutex_unlock(&eng->mu);

        if (is_cur) engine_broadcast_player(eng);
        sb_watch_info_free(&w);
    }
    sb_arena_free(&arena);
    sb_buf_free(&body);
    free(vid);
}

static void worker_queue_more(sb_engine_t *eng, void *arg) {
    (void)arg;
    size_t added = 0;
    sb_err_t err;
    (void)engine_handle_queue_more(eng, &added, &err);
}

typedef struct {
    size_t idx;
    char vid[64];
} prefetch_arg_t;

static void worker_prefetch_next(sb_engine_t *eng, void *arg) {
    prefetch_arg_t *pa = arg;
    sb_resolved_stream_t rs;
    memset(&rs, 0, sizeof(rs));
    bool is_off = false;
    sb_err_t err;
    if (resolve_playable(eng, pa->vid, &rs, &is_off, &err)) {
        pthread_mutex_lock(&eng->mu);
        bool still = eng->pb.has_prefetched_next &&
                     eng->pb.prefetched_idx == pa->idx &&
                     strcmp(eng->pb.prefetched_vid, pa->vid) == 0;
        sb_player_t *p = eng->player;
        pthread_mutex_unlock(&eng->mu);
        if (still && p) {
            (void)sb_player_prefetch_next(p, pa->vid, rs.url, rs.user_agent,
                                          rs.has_loudness_db, rs.loudness_db);
        }
        sb_resolved_stream_free(&rs);
    } else {
        SB_WARN("engine", "stream prefetch resolve failed for %s: %s", pa->vid, err.message);
        pthread_mutex_lock(&eng->mu);
        if (eng->pb.has_prefetched_next && eng->pb.prefetched_idx == pa->idx &&
            strcmp(eng->pb.prefetched_vid, pa->vid) == 0) {
            eng->pb.has_prefetched_next = false;
            eng->pb.prefetched_vid[0] = '\0';
        }
        pthread_mutex_unlock(&eng->mu);
    }
    free(pa);
}

static void maybe_prefetch_next(sb_engine_t *eng, double position, double duration) {
    if (duration <= 0.0) return;

    prefetch_arg_t *pa = NULL;
    pthread_mutex_lock(&eng->mu);
    uint8_t xfade = eng->start_cfg.crossfade_secs > 12 ? 12 : eng->start_cfg.crossfade_secs;
    double lead = (double)xfade + 14.0;
    if (lead < SB_PREFETCH_LEAD_SECS) lead = SB_PREFETCH_LEAD_SECS;
    if ((duration - position) <= lead) {
        size_t nidx = 0;
        const char *nvid = NULL;
        if (sb_queue_next_track_target(&eng->queue, eng->pb.repeat, &nidx, &nvid)) {
            if (!eng->pb.has_prefetched_next || eng->pb.prefetched_idx != nidx ||
                strcmp(eng->pb.prefetched_vid, nvid) != 0) {
                eng->pb.has_prefetched_next = true;
                eng->pb.prefetched_idx = nidx;
                snprintf(eng->pb.prefetched_vid, sizeof(eng->pb.prefetched_vid), "%s", nvid);
                pa = calloc(1, sizeof(*pa));
                if (pa) {
                    pa->idx = nidx;
                    snprintf(pa->vid, sizeof(pa->vid), "%s", nvid);
                }
            }
        }
    }
    pthread_mutex_unlock(&eng->mu);

    if (pa && !spawn_worker(eng, worker_prefetch_next, pa)) {
        free(pa);
    }
}

static bool engine_play_index_at(sb_engine_t *eng, size_t idx, double seek_secs, sb_err_t *err) {
    char video_id[64] = {0};
    char next_vid[64] = {0};

    pthread_mutex_lock(&eng->mu);
    if (!eng->player) {
        pthread_mutex_unlock(&eng->mu);
        sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
        return false;
    }
    if (idx >= eng->queue.items.len) {
        pthread_mutex_unlock(&eng->mu);
        sb_err_set(err, SB_ERR_BAD_ARGS, "queue index out of range");
        return false;
    }
    const char *vid = eng->queue.items.items[idx].video_id;
    if (!vid || !vid[0]) {
        pthread_mutex_unlock(&eng->mu);
        sb_err_set(err, SB_ERR_BAD_ARGS, "track missing videoId");
        return false;
    }
    snprintf(video_id, sizeof(video_id), "%s", vid);
    if (idx + 1 < eng->queue.items.len && eng->queue.items.items[idx + 1].video_id) {
        snprintf(next_vid, sizeof(next_vid), "%s", eng->queue.items.items[idx + 1].video_id);
    }

    eng->queue.has_index = true;
    eng->queue.index = idx;
    eng->pb.buffering = true;
    eng->pb.ended = false;
    eng->pb.position = seek_secs > 0.0 ? seek_secs : 0.0;
    eng->pb.at_ms = sb_now_ms();
    eng->pb.has_prefetched_next = false;
    eng->pb.prefetched_vid[0] = '\0';
    pthread_mutex_unlock(&eng->mu);

    engine_broadcast_queue(eng);
    engine_broadcast_player(eng);

    sb_resolved_stream_t resolved;
    memset(&resolved, 0, sizeof(resolved));
    bool is_offline = false;
    if (!resolve_playable(eng, video_id, &resolved, &is_offline, err)) {
        pthread_mutex_lock(&eng->mu);
        eng->pb.buffering = false;
        pthread_mutex_unlock(&eng->mu);
        engine_broadcast_player(eng);
        return false;
    }

    pthread_mutex_lock(&eng->mu);
    sb_player_t *p = eng->player;
    if (idx < eng->queue.items.len) {
        sb_resolved_stream_backfill_track(&resolved, &eng->queue.items.items[idx]);
    }
    snprintf(eng->pb.audio_itag, sizeof(eng->pb.audio_itag), "%u", resolved.itag);
    eng->pb.offline_playing = is_offline;
    if (resolved.duration_secs > 0.0) {
        eng->pb.duration = resolved.duration_secs;
    }
    pthread_mutex_unlock(&eng->mu);

    if (!p) {
        sb_resolved_stream_free(&resolved);
        sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
        return false;
    }

    if (!sb_player_load_url(p, video_id, resolved.url, resolved.user_agent, false,
                            seek_secs > 0.0 ? seek_secs : 0.0,
                            resolved.has_loudness_db, resolved.loudness_db)) {
        sb_resolved_stream_free(&resolved);
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "failed to load stream into audio player");
        return false;
    }
    sb_resolved_stream_free(&resolved);

    pthread_mutex_lock(&eng->mu);
    eng->pb.track_loaded = true;
    pthread_mutex_unlock(&eng->mu);

    engine_save_playback_state(eng);
    if (!is_offline) {
        char *lvid = xstrdup(video_id);
        if (lvid && !spawn_worker(eng, worker_like_refresh, lvid)) free(lvid);
    }
    if (next_vid[0]) {
        char *pvid = xstrdup(next_vid);
        if (pvid && !spawn_worker(eng, worker_prewarm, pvid)) free(pvid);
    }
    engine_broadcast_player(eng);
    return true;
}

static bool engine_start_queue(sb_engine_t *eng, sb_track_list_t *tracks,
                               const char *target_vid, const char *continuation,
                               bool shuffle, const char *like_status,
                               sb_buf_t *player_out, sb_err_t *err) {
    if (tracks->len == 0) {
        sb_err_set(err, SB_ERR_PAGE_ERROR, "no playable tracks returned for request");
        return false;
    }

    if (shuffle && tracks->len > 1) {
        size_t pos = tracks->len;
        if (target_vid && target_vid[0]) {
            for (size_t i = 0; i < tracks->len; i++) {
                if (tracks->items[i].video_id && strcmp(tracks->items[i].video_id, target_vid) == 0) {
                    pos = i;
                    break;
                }
            }
        }
        if (pos < tracks->len) {
            sb_track_t tmp = tracks->items[0];
            tracks->items[0] = tracks->items[pos];
            tracks->items[pos] = tmp;
            sb_queue_shuffle_slice(&tracks->items[1], tracks->len - 1, sb_now_ms());
        } else {
            sb_queue_shuffle_slice(tracks->items, tracks->len, sb_now_ms());
        }
    }

    size_t start_idx = 0;
    if (target_vid && target_vid[0]) {
        for (size_t i = 0; i < tracks->len; i++) {
            if (tracks->items[i].video_id && strcmp(tracks->items[i].video_id, target_vid) == 0) {
                start_idx = i;
                break;
            }
        }
    }

    pthread_mutex_lock(&eng->mu);
    like_map_cache_tracks(&eng->pb.like_cache, tracks);
    if (like_status && like_status[0] && tracks->items[start_idx].video_id &&
        tracks->items[start_idx].video_id[0]) {
        like_map_set(&eng->pb.like_cache, tracks->items[start_idx].video_id, like_status);
    }
    sb_track_list_free(&eng->queue.items);
    eng->queue.items = *tracks;
    sb_track_list_init(tracks);
    eng->queue.has_index = true;
    eng->queue.index = start_idx;
    sb_queue_set_continuation(&eng->queue, continuation);
    eng->queue.version++;
    eng->pb.shuffled = shuffle;
    pthread_mutex_unlock(&eng->mu);

    if (!engine_play_index_at(eng, start_idx, 0.0, err)) {
        return false;
    }

    if (player_out) {
        pthread_mutex_lock(&eng->mu);
        format_player_locked(eng, player_out, NULL);
        pthread_mutex_unlock(&eng->mu);
    }
    return true;
}

static bool engine_advance_queue(sb_engine_t *eng, int delta, sb_err_t *err) {
    bool has_target = false;
    size_t target_idx = 0;
    bool need_more = false;

    pthread_mutex_lock(&eng->mu);
    size_t len = eng->queue.items.len;
    if (len == 0) {
        pthread_mutex_unlock(&eng->mu);
        return true;
    }
    int64_t cur = eng->queue.has_index ? (int64_t)eng->queue.index : -1;
    int64_t next = cur + (int64_t)delta;
    if (next >= 0 && (size_t)next < len) {
        has_target = true;
        target_idx = (size_t)next;
    } else if (eng->pb.repeat == SB_REPEAT_ALL) {
        int64_t rem = next % (int64_t)len;
        if (rem < 0) rem += (int64_t)len;
        has_target = true;
        target_idx = (size_t)rem;
    }
    need_more = has_target && (target_idx + 2 >= len) &&
                eng->queue.continuation && eng->queue.continuation[0] != '\0';
    pthread_mutex_unlock(&eng->mu);

    if (has_target) {
        if (!engine_play_index_at(eng, target_idx, 0.0, err)) return false;
        if (need_more) (void)spawn_worker(eng, worker_queue_more, NULL);
    } else if (delta > 0) {
        pthread_mutex_lock(&eng->mu);
        eng->pb.ended = true;
        eng->pb.playing = false;
        pthread_mutex_unlock(&eng->mu);
        engine_broadcast_player(eng);
    }
    return true;
}

static bool engine_seek_to(sb_engine_t *eng, double seconds, sb_err_t *err) {
    double clamped = seconds > 0.0 ? seconds : 0.0;
    pthread_mutex_lock(&eng->mu);
    sb_player_t *p = eng->player;
    if (!p) {
        pthread_mutex_unlock(&eng->mu);
        sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
        return false;
    }
    eng->pb.position = (eng->pb.duration > 0.0 && clamped > eng->pb.duration)
                           ? eng->pb.duration
                           : clamped;
    eng->pb.at_ms = sb_now_ms();
    pthread_mutex_unlock(&eng->mu);

    (void)sb_player_seek(p, clamped);
    engine_broadcast_player(eng);
    engine_save_playback_state(eng);
    return true;
}

static bool engine_set_volume(sb_engine_t *eng, uint8_t level, sb_err_t *err) {
    pthread_mutex_lock(&eng->mu);
    sb_player_t *p = eng->player;
    if (!p) {
        pthread_mutex_unlock(&eng->mu);
        sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
        return false;
    }
    eng->pb.volume = level;
    pthread_mutex_unlock(&eng->mu);

    (void)sb_player_set_volume(p, level);
    engine_broadcast_player(eng);
    engine_save_playback_state(eng);
    return true;
}

static bool engine_resume_or_unpause(sb_engine_t *eng, sb_err_t *err) {
    bool need_load = false;
    size_t idx = 0;
    double start_at = 0.0;
    sb_player_t *p = NULL;

    pthread_mutex_lock(&eng->mu);
    eng->pb.want_resume_play = false;
    p = eng->player;
    if (!eng->pb.track_loaded || eng->pb.ended) {
        if (eng->queue.has_index && eng->queue.index < eng->queue.items.len) {
            need_load = true;
            idx = eng->queue.index;
            start_at = eng->pb.ended ? 0.0 : eng->pb.position;
        }
    }
    pthread_mutex_unlock(&eng->mu);

    if (need_load) {
        return engine_play_index_at(eng, idx, start_at, err);
    }
    if (!p) {
        sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
        return false;
    }
    (void)sb_player_set_paused(p, false);
    return true;
}

static bool engine_handle_transport(sb_engine_t *eng, sb_transport_t action, sb_err_t *err) {
    switch (action) {
        case SB_TRANSPORT_PLAY:
            return engine_resume_or_unpause(eng, err);
        case SB_TRANSPORT_PAUSE: {
            pthread_mutex_lock(&eng->mu);
            sb_player_t *p = eng->player;
            eng->pb.want_resume_play = false;
            if (p) eng->pb.playing = false;
            pthread_mutex_unlock(&eng->mu);
            if (!p) {
                sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
                return false;
            }
            (void)sb_player_set_paused(p, true);
            engine_save_playback_state(eng);
            return true;
        }
        case SB_TRANSPORT_TOGGLE: {
            pthread_mutex_lock(&eng->mu);
            bool playing = eng->pb.playing;
            sb_player_t *p = eng->player;
            eng->pb.want_resume_play = false;
            if (playing && p) eng->pb.playing = false;
            pthread_mutex_unlock(&eng->mu);
            if (playing) {
                if (!p) {
                    sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
                    return false;
                }
                (void)sb_player_set_paused(p, true);
                engine_save_playback_state(eng);
                return true;
            }
            return engine_resume_or_unpause(eng, err);
        }
        case SB_TRANSPORT_NEXT:
            return engine_advance_queue(eng, 1, err);
        case SB_TRANSPORT_PREVIOUS: {
            pthread_mutex_lock(&eng->mu);
            double pos = eng->pb.position;
            sb_player_t *p = eng->player;
            pthread_mutex_unlock(&eng->mu);
            if (pos > 3.0) {
                if (!p) {
                    sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
                    return false;
                }
                (void)sb_player_seek(p, 0.0);
                return true;
            }
            return engine_advance_queue(eng, -1, err);
        }
    }
    return true;
}

/* ---------- Player event handling (runs on loop thread, spawns workers for I/O) ---------- */

typedef struct {
    size_t idx;
    double position;
    char vid[64];
} heal_arg_t;

static void worker_stream_heal(sb_engine_t *eng, void *arg) {
    heal_arg_t *ha = arg;
    sb_stream_resolver_invalidate(eng->streams, ha->vid);
    sb_err_t err;
    if (!engine_play_index_at(eng, ha->idx, ha->position, &err)) {
        SB_WARN("engine", "stream auto-heal failed for %s: %s", ha->vid, err.message);
        pthread_mutex_lock(&eng->mu);
        eng->pb.track_loaded = false;
        eng->pb.playing = false;
        eng->pb.buffering = false;
        pthread_mutex_unlock(&eng->mu);
        engine_broadcast_player(eng);
    }
    free(ha);
}

typedef struct {
    size_t idx;
    bool near_end;
} ended_arg_t;

static void worker_play_ended_next(sb_engine_t *eng, void *arg) {
    ended_arg_t *ea = arg;
    sb_err_t err;
    (void)engine_play_index_at(eng, ea->idx, 0.0, &err);
    if (ea->near_end) {
        size_t added = 0;
        (void)engine_handle_queue_more(eng, &added, &err);
    }
    free(ea);
}

static void handle_player_event(sb_engine_t *eng, const sb_player_event_t *ev) {
    switch (ev->kind) {
        case SB_PEV_STATE: {
            bool should_save = false;
            double eff_dur = 0.0;
            pthread_mutex_lock(&eng->mu);
            /* Drop stale pre-seek position updates queued before a newer seek/load */
            if (eng->player && ev->seek_epoch != sb_player_seek_epoch(eng->player)) {
                pthread_mutex_unlock(&eng->mu);
                break;
            }
            uint64_t now = sb_now_ms();
            eng->pb.playing = ev->playing;
            eng->pb.buffering = ev->buffering;
            eng->pb.position = ev->position;
            if (ev->duration > 0.0) eng->pb.duration = ev->duration;
            eng->pb.at_ms = now;
            should_save = ev->playing && (now - eng->pb.last_saved_ms >= SB_STATE_SAVE_INTERVAL_MS);
            eff_dur = eng->pb.duration;
            pthread_mutex_unlock(&eng->mu);

            if (ev->playing && !ev->buffering) {
                maybe_prefetch_next(eng, ev->position, eff_dur);
            }
            engine_broadcast_player(eng);
            if (should_save) {
                engine_save_playback_state(eng);
            }
            break;
        }
        case SB_PEV_GAPLESS: {
            bool is_offline = sb_offline_is_cached(eng->offline, ev->video_id);
            bool found = false;
            bool need_more = false;
            char following_vid[64] = {0};

            pthread_mutex_lock(&eng->mu);
            size_t target_idx = 0;
            const char *nvid = NULL;
            if (sb_queue_next_track_target(&eng->queue, eng->pb.repeat, &target_idx, &nvid) &&
                strcmp(nvid, ev->video_id) == 0) {
                found = true;
            } else {
                for (size_t i = 0; i < eng->queue.items.len; i++) {
                    if (eng->queue.items.items[i].video_id &&
                        strcmp(eng->queue.items.items[i].video_id, ev->video_id) == 0) {
                        target_idx = i;
                        found = true;
                        break;
                    }
                }
            }
            eng->pb.position = 0.0;
            if (ev->duration > 0.0) eng->pb.duration = ev->duration;
            eng->pb.playing = true;
            eng->pb.buffering = false;
            eng->pb.ended = false;
            eng->pb.track_loaded = true;
            eng->pb.offline_playing = is_offline;
            eng->pb.at_ms = sb_now_ms();
            eng->pb.has_prefetched_next = false;
            eng->pb.prefetched_vid[0] = '\0';

            if (found) {
                eng->queue.has_index = true;
                eng->queue.index = target_idx;
                if (eng->queue.items.items[target_idx].duration <= 0.0 && ev->duration > 0.0) {
                    eng->queue.items.items[target_idx].duration = ev->duration;
                }
                need_more = (target_idx + 3 >= eng->queue.items.len) &&
                            eng->queue.continuation && eng->queue.continuation[0] != '\0';
                const char *fvid = NULL;
                if (sb_queue_next_track_target(&eng->queue, eng->pb.repeat, NULL, &fvid) && fvid) {
                    snprintf(following_vid, sizeof(following_vid), "%s", fvid);
                }
            }
            pthread_mutex_unlock(&eng->mu);

            if (found) {
                engine_save_playback_state(eng);
                engine_broadcast_queue(eng);
                engine_broadcast_player(eng);
                if (!is_offline) {
                    char *lvid = xstrdup(ev->video_id);
                    if (lvid && !spawn_worker(eng, worker_like_refresh, lvid)) free(lvid);
                }
            }
            if (need_more) (void)spawn_worker(eng, worker_queue_more, NULL);
            if (following_vid[0]) {
                char *pvid = xstrdup(following_vid);
                if (pvid && !spawn_worker(eng, worker_prewarm, pvid)) free(pvid);
            }
            break;
        }
        case SB_PEV_ENDED: {
            size_t tidx = 0;
            bool has_target = false;
            bool near_end = false;
            pthread_mutex_lock(&eng->mu);
            if (sb_queue_next_track_target(&eng->queue, eng->pb.repeat, &tidx, NULL)) {
                has_target = true;
                near_end = (tidx + 2 >= eng->queue.items.len) &&
                           eng->queue.continuation && eng->queue.continuation[0] != '\0';
            } else {
                eng->pb.ended = true;
                eng->pb.playing = false;
            }
            pthread_mutex_unlock(&eng->mu);

            if (has_target) {
                ended_arg_t *ea = malloc(sizeof(*ea));
                if (ea) {
                    ea->idx = tidx;
                    ea->near_end = near_end;
                    if (!spawn_worker(eng, worker_play_ended_next, ea)) free(ea);
                }
            } else {
                engine_broadcast_player(eng);
            }
            break;
        }
        case SB_PEV_STREAM_EXPIRED: {
            SB_WARN("engine", "stream URL expired at %.1fs (%s); attempting auto-heal",
                    ev->position, ev->message);
            heal_arg_t *ha = NULL;
            char invalidate_vid[64] = {0};

            pthread_mutex_lock(&eng->mu);
            const char *cur_vid = sb_queue_current_video_id(&eng->queue);
            if (eng->queue.has_index && cur_vid) {
                snprintf(invalidate_vid, sizeof(invalidate_vid), "%s", cur_vid);
                uint64_t now = sb_now_ms();
                bool allowed = strcmp(eng->pb.last_heal_vid, cur_vid) != 0 ||
                               (now - eng->pb.last_heal_ms) >= SB_STREAM_HEAL_COOLDOWN_MS;
                if (allowed) {
                    snprintf(eng->pb.last_heal_vid, sizeof(eng->pb.last_heal_vid), "%s", cur_vid);
                    eng->pb.last_heal_ms = now;
                    ha = calloc(1, sizeof(*ha));
                    if (ha) {
                        ha->idx = eng->queue.index;
                        ha->position = ev->position;
                        snprintf(ha->vid, sizeof(ha->vid), "%s", cur_vid);
                    }
                }
            }
            pthread_mutex_unlock(&eng->mu);

            if (ha) {
                if (spawn_worker(eng, worker_stream_heal, ha)) break;
                free(ha);
            }
            if (invalidate_vid[0]) sb_stream_resolver_invalidate(eng->streams, invalidate_vid);
            pthread_mutex_lock(&eng->mu);
            eng->pb.track_loaded = false;
            eng->pb.playing = false;
            eng->pb.buffering = false;
            pthread_mutex_unlock(&eng->mu);
            engine_broadcast_player(eng);
            break;
        }
        case SB_PEV_ERROR: {
            SB_WARN("engine", "audio playback error: %s", ev->message);
            char vid[64] = {0};
            pthread_mutex_lock(&eng->mu);
            const char *cur = sb_queue_current_video_id(&eng->queue);
            if (cur) snprintf(vid, sizeof(vid), "%s", cur);
            eng->pb.track_loaded = false;
            eng->pb.playing = false;
            eng->pb.buffering = false;
            pthread_mutex_unlock(&eng->mu);
            if (vid[0]) sb_stream_resolver_invalidate(eng->streams, vid);
            engine_broadcast_player(eng);
            break;
        }
    }
}

/* ---------- MPRIS command dispatch ---------- */

typedef struct {
    sb_mpris_cmd_t cmd;
    double arg;
} mpris_work_t;

static void worker_mpris_cmd(sb_engine_t *eng, void *raw) {
    mpris_work_t *mw = raw;
    sb_err_t err;
    switch (mw->cmd) {
        case SB_MPRIS_PLAY: (void)engine_handle_transport(eng, SB_TRANSPORT_PLAY, &err); break;
        case SB_MPRIS_PAUSE: (void)engine_handle_transport(eng, SB_TRANSPORT_PAUSE, &err); break;
        case SB_MPRIS_PLAY_PAUSE: (void)engine_handle_transport(eng, SB_TRANSPORT_TOGGLE, &err); break;
        case SB_MPRIS_STOP: {
            pthread_mutex_lock(&eng->mu);
            sb_player_t *p = eng->player;
            pthread_mutex_unlock(&eng->mu);
            if (p) (void)sb_player_stop(p);
            break;
        }
        case SB_MPRIS_NEXT: (void)engine_handle_transport(eng, SB_TRANSPORT_NEXT, &err); break;
        case SB_MPRIS_PREVIOUS: (void)engine_handle_transport(eng, SB_TRANSPORT_PREVIOUS, &err); break;
        case SB_MPRIS_SEEK_REL: {
            pthread_mutex_lock(&eng->mu);
            double cur = eng->pb.position;
            pthread_mutex_unlock(&eng->mu);
            (void)engine_seek_to(eng, cur + mw->arg, &err);
            break;
        }
        case SB_MPRIS_SET_POS:
            (void)engine_seek_to(eng, mw->arg, &err);
            break;
        case SB_MPRIS_SET_VOL: {
            double v = mw->arg;
            if (v < 0.0) v = 0.0;
            if (v > 1.0) v = 1.0;
            (void)engine_set_volume(eng, (uint8_t)lround(v * 100.0), &err);
            break;
        }
    }
    free(mw);
}

static void on_mpris_cmd(sb_mpris_cmd_t cmd, double arg, void *ud) {
    sb_engine_t *eng = ud;
    mpris_work_t *mw = malloc(sizeof(*mw));
    if (!mw) return;
    mw->cmd = cmd;
    mw->arg = arg;
    if (!spawn_worker(eng, worker_mpris_cmd, mw)) free(mw);
}

/* ---------- InnerTube & feature handlers ---------- */

static bool require_signed_in(sb_engine_t *eng, const char *msg, sb_err_t *err) {
    if (!sb_auth_is_signed_in(eng->auth)) {
        sb_err_set(err, SB_ERR_NOT_SIGNED_IN, "%s", msg);
        return false;
    }
    return true;
}

static bool handle_search(sb_engine_t *eng, const char *q, bool has_filter,
                          sb_search_filter_t filter, const char *cont,
                          sb_buf_t *out, sb_err_t *err) {
    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    if (cont && cont[0]) sb_jw_kv_str(&jw, "continuation", cont);
    else sb_jw_kv_str(&jw, "query", q ? q : "");
    if (has_filter) sb_jw_kv_str(&jw, "params", sb_parse_search_filter_params(filter));
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 32768);
    sb_json_t *data = NULL;
    bool ok = sb_innertube_call(&eng->innertube, "search", body.data, 20, &arena, &data, err);
    sb_buf_free(&body);
    if (ok && data) {
        ok = sb_parse_search(data, has_filter, out);
    }
    sb_arena_free(&arena);
    return ok;
}

static bool handle_suggest(sb_engine_t *eng, const char *q, sb_buf_t *out, sb_err_t *err) {
    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "input", q);
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 8192);
    sb_json_t *data = NULL;
    bool ok = sb_innertube_call(&eng->innertube, "music/get_search_suggestions",
                                body.data, 8, &arena, &data, err);
    sb_buf_free(&body);
    if (ok && data) {
        sb_buf_t arr;
        sb_buf_init(&arr);
        (void)sb_parse_suggestions(data, &arr);
        sb_jw_t ojw;
        sb_jw_init(&ojw, out, false);
        sb_jw_obj_begin(&ojw);
        sb_jw_key(&ojw, "suggestions");
        if (arr.data && arr.len) sb_jw_raw(&ojw, arr.data, arr.len);
        else { sb_jw_arr_begin(&ojw); sb_jw_arr_end(&ojw); }
        sb_jw_obj_end(&ojw);
        sb_buf_free(&arr);
    }
    sb_arena_free(&arena);
    return ok;
}

static bool handle_browse(sb_engine_t *eng, const char *id, const char *cont,
                          sb_buf_t *out, sb_err_t *err) {
    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    if (cont && cont[0]) sb_jw_kv_str(&jw, "continuation", cont);
    else sb_jw_kv_str(&jw, "browseId", id);
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 32768);
    sb_json_t *data = NULL;
    bool ok = sb_innertube_call(&eng->innertube, "browse", body.data, 20, &arena, &data, err);
    sb_buf_free(&body);
    if (ok && data) {
        ok = sb_parse_browse(id, data, out);
    }
    sb_arena_free(&arena);
    return ok;
}

static const char *item_dedupe_key(const sb_json_t *it) {
    static const char *const keys[3] = { "videoId", "browseId", "playlistId" };
    for (int i = 0; i < 3; i++) {
        const char *s = NULL;
        if (sb_json_as_str(sb_json_obj_get(it, keys[i]), &s, NULL) && s && s[0]) {
            return s;
        }
    }
    return NULL;
}

typedef struct {
    char **keys;
    size_t len;
    size_t cap;
} str_set_t;

static void str_set_free(str_set_t *s) {
    for (size_t i = 0; i < s->len; i++) free(s->keys[i]);
    free(s->keys);
    memset(s, 0, sizeof(*s));
}

static bool str_set_insert(str_set_t *s, const char *k) {
    if (!k || !k[0]) return false;
    for (size_t i = 0; i < s->len; i++) {
        if (strcmp(s->keys[i], k) == 0) return false;
    }
    if (s->len == s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 64;
        char **nv = realloc(s->keys, ncap * sizeof(*nv));
        if (!nv) return false;
        s->keys = nv;
        s->cap = ncap;
    }
    s->keys[s->len++] = xstrdup(k);
    return true;
}

static bool handle_library(sb_engine_t *eng, sb_library_section_t section,
                           sb_buf_t *out, sb_err_t *err) {
    if (!require_signed_in(eng, "sign in to access library", err)) return false;
    const char *id = sb_parse_library_browse_id(section);

    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "browseId", id);
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 32768);
    sb_json_t *data = NULL;
    bool ok = sb_innertube_call(&eng->innertube, "browse", body.data, 15, &arena, &data, err);
    sb_buf_free(&body);
    if (!ok || !data) {
        sb_arena_free(&arena);
        return false;
    }

    sb_buf_t parsed_buf;
    sb_buf_init(&parsed_buf);
    (void)sb_parse_browse(id, data, &parsed_buf);

    sb_buf_t token;
    sb_buf_init(&token);
    (void)sb_parse_grid_token(data, &token);
    sb_arena_free(&arena);

    sb_arena_t out_arena;
    sb_arena_init(&out_arena, 32768);
    sb_json_t *root = sb_json_parse(&out_arena, parsed_buf.data ? parsed_buf.data : "{}",
                                    parsed_buf.len, NULL, 0);
    sb_buf_free(&parsed_buf);

    if (root && root->type == SB_JSON_OBJ) {
        sb_json_t *secs = (sb_json_t *)sb_json_obj_get(root, "sections");
        if (secs && secs->type == SB_JSON_ARR && token.data && token.len > 0) {
            str_set_t seen = {0};
            for (size_t si = 0; si < secs->u.arr.len; si++) {
                const sb_json_t *items = sb_json_obj_get(secs->u.arr.items[si], "items");
                if (items && items->type == SB_JSON_ARR) {
                    for (size_t ii = 0; ii < items->u.arr.len; ii++) {
                        (void)str_set_insert(&seen, item_dedupe_key(items->u.arr.items[ii]));
                    }
                }
            }

            /* Collect extra grid items as raw JSON strings to append into last section. */
            sb_buf_t extra_items;
            sb_buf_init(&extra_items);
            uint64_t deadline = sb_now_ms() + SB_LIBRARY_PAGING_BUDGET_MS;

            for (int page = 0; page < 50 && token.len > 0 && sb_now_ms() < deadline; page++) {
                sb_buf_t pbody;
                sb_buf_init(&pbody);
                sb_jw_t pjw;
                sb_jw_init(&pjw, &pbody, false);
                sb_jw_obj_begin(&pjw);
                sb_jw_kv_str(&pjw, "continuation", token.data);
                sb_jw_obj_end(&pjw);

                sb_arena_t pa;
                sb_arena_init(&pa, 16384);
                sb_json_t *more = NULL;
                sb_err_t perr;
                bool mok = sb_innertube_call(&eng->innertube, "browse", pbody.data, 12, &pa, &more, &perr);
                sb_buf_free(&pbody);
                if (!mok || !more) {
                    sb_arena_free(&pa);
                    break;
                }

                sb_buf_t pitems, next_tok;
                sb_buf_init(&pitems);
                sb_buf_init(&next_tok);
                (void)sb_parse_grid_page(more, 240, &pitems, &next_tok);
                sb_arena_free(&pa);

                size_t fresh = 0;
                if (pitems.data && pitems.len > 0) {
                    sb_arena_t ia;
                    sb_arena_init(&ia, 16384);
                    sb_json_t *arr = sb_json_parse(&ia, pitems.data, pitems.len, NULL, 0);
                    if (arr && arr->type == SB_JSON_ARR) {
                        for (size_t i = 0; i < arr->u.arr.len; i++) {
                            const char *k = item_dedupe_key(arr->u.arr.items[i]);
                            if (k && str_set_insert(&seen, k)) {
                                if (extra_items.len > 0) sb_buf_append_ch(&extra_items, ',');
                                sb_jw_t ejw;
                                sb_jw_init(&ejw, &extra_items, false);
                                sb_jw_value(&ejw, arr->u.arr.items[i]);
                                fresh++;
                            }
                        }
                    }
                    sb_arena_free(&ia);
                }
                sb_buf_free(&pitems);

                sb_buf_clear(&token);
                if (next_tok.data && next_tok.len > 0) {
                    sb_buf_append(&token, next_tok.data, next_tok.len);
                }
                sb_buf_free(&next_tok);
                if (fresh == 0) break;
            }
            str_set_free(&seen);

            if (extra_items.len > 0) {
                /* Re-serialize root injecting extra_items into the last section's items array. */
                sb_buf_t patched;
                sb_buf_init(&patched);
                sb_jw_t rjw;
                sb_jw_init(&rjw, &patched, false);
                sb_jw_obj_begin(&rjw);
                for (size_t k = 0; k < root->u.obj.len; k++) {
                    const char *key = root->u.obj.entries[k].key;
                    sb_jw_key(&rjw, key);
                    if (strcmp(key, "sections") == 0) {
                        sb_jw_arr_begin(&rjw);
                        if (secs->u.arr.len == 0) {
                            sb_jw_obj_begin(&rjw);
                            sb_jw_kv_str(&rjw, "title", "");
                            sb_jw_key(&rjw, "items");
                            sb_jw_arr_begin(&rjw);
                            sb_jw_raw(&rjw, extra_items.data, extra_items.len);
                            sb_jw_arr_end(&rjw);
                            sb_jw_kv_null(&rjw, "more");
                            sb_jw_obj_end(&rjw);
                        } else {
                            for (size_t si = 0; si < secs->u.arr.len; si++) {
                                if (si + 1 < secs->u.arr.len) {
                                    sb_jw_value(&rjw, secs->u.arr.items[si]);
                                } else {
                                    const sb_json_t *sec = secs->u.arr.items[si];
                                    sb_jw_obj_begin(&rjw);
                                    for (size_t sk = 0; sk < sec->u.obj.len; sk++) {
                                        sb_jw_key(&rjw, sec->u.obj.entries[sk].key);
                                        if (strcmp(sec->u.obj.entries[sk].key, "items") == 0 &&
                                            sec->u.obj.entries[sk].val->type == SB_JSON_ARR) {
                                            const sb_json_t *ia = sec->u.obj.entries[sk].val;
                                            sb_jw_arr_begin(&rjw);
                                            for (size_t ii = 0; ii < ia->u.arr.len; ii++) {
                                                sb_jw_value(&rjw, ia->u.arr.items[ii]);
                                            }
                                            sb_jw_raw(&rjw, extra_items.data, extra_items.len);
                                            sb_jw_arr_end(&rjw);
                                        } else {
                                            sb_jw_value(&rjw, sec->u.obj.entries[sk].val);
                                        }
                                    }
                                    sb_jw_obj_end(&rjw);
                                }
                            }
                        }
                        sb_jw_arr_end(&rjw);
                    } else {
                        sb_jw_value(&rjw, root->u.obj.entries[k].val);
                    }
                }
                sb_jw_obj_end(&rjw);
                sb_buf_free(&extra_items);
                if (patched.data) {
                    sb_buf_append(out, patched.data, patched.len);
                }
                sb_buf_free(&patched);
            } else {
                sb_jw_t rjw;
                sb_jw_init(&rjw, out, false);
                sb_jw_value(&rjw, root);
            }
        } else {
            sb_jw_t rjw;
            sb_jw_init(&rjw, out, false);
            sb_jw_value(&rjw, root);
        }

        if (section == SB_LIB_SONGS) {
            const sb_json_t *tracks = sb_json_obj_get(root, "tracks");
            if (tracks && tracks->type == SB_JSON_ARR) {
                pthread_mutex_lock(&eng->mu);
                for (size_t i = 0; i < tracks->u.arr.len; i++) {
                    const char *vid = NULL;
                    if (sb_json_as_str(sb_json_obj_get(tracks->u.arr.items[i], "videoId"), &vid, NULL) &&
                        vid && vid[0]) {
                        like_map_set(&eng->pb.like_cache, vid, "LIKE");
                    }
                }
                pthread_mutex_unlock(&eng->mu);
            }
        }
    }

    sb_buf_free(&token);
    sb_arena_free(&out_arena);
    return out->len > 0;
}

static bool handle_lyrics(sb_engine_t *eng, const char *vid, sb_buf_t *out, sb_err_t *err) {
    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "videoId", vid);
    sb_jw_kv_bool(&jw, "isAudioOnly", true);
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 16384);
    sb_json_t *next_data = NULL;
    bool ok = sb_innertube_call(&eng->innertube, "next", body.data, 20, &arena, &next_data, err);
    sb_buf_free(&body);
    if (!ok || !next_data) {
        sb_arena_free(&arena);
        return false;
    }

    sb_watch_info_t info;
    sb_parse_watch_info(next_data, &info);
    sb_arena_free(&arena);

    if (!info.lyrics_id || !info.lyrics_id[0]) {
        sb_watch_info_free(&info);
        sb_buf_append_str(out, "{\"kind\":\"none\",\"lines\":[],\"text\":\"\",\"source\":\"\"}");
        return true;
    }

    sb_buf_t lbody;
    sb_buf_init(&lbody);
    sb_jw_t ljw;
    sb_jw_init(&ljw, &lbody, false);
    sb_jw_obj_begin(&ljw);
    sb_jw_kv_str(&ljw, "browseId", info.lyrics_id);
    sb_jw_obj_end(&ljw);
    sb_watch_info_free(&info);

    sb_arena_t ta;
    sb_arena_init(&ta, 16384);
    sb_json_t *timed = NULL;
    sb_err_t terr;
    if (sb_innertube_call_mobile(&eng->innertube, "browse", lbody.data, 20, &ta, &timed, &terr) && timed) {
        sb_buf_t tmp;
        sb_buf_init(&tmp);
        if (sb_parse_lyrics(timed, NULL, &tmp) && tmp.data && strstr(tmp.data, "\"kind\":\"timed\"")) {
            sb_buf_append(out, tmp.data, tmp.len);
            sb_buf_free(&tmp);
            sb_arena_free(&ta);
            sb_buf_free(&lbody);
            return true;
        }
        sb_buf_free(&tmp);
    }
    sb_arena_free(&ta);

    sb_arena_t pa;
    sb_arena_init(&pa, 16384);
    sb_json_t *plain = NULL;
    ok = sb_innertube_call(&eng->innertube, "browse", lbody.data, 20, &pa, &plain, err);
    sb_buf_free(&lbody);
    if (ok && plain) {
        ok = sb_parse_lyrics(NULL, plain, out);
    }
    sb_arena_free(&pa);
    return ok;
}

static bool handle_like(sb_engine_t *eng, const char *vid, sb_like_status_t st,
                        sb_buf_t *out, sb_err_t *err) {
    if (!require_signed_in(eng, "sign in required", err)) return false;
    const char *ep = st == SB_LIKE_LIKE    ? "like/like"
                   : st == SB_LIKE_DISLIKE ? "like/dislike"
                                           : "like/removelike";
    const char *sstr = sb_like_status_str(st);

    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_key(&jw, "target");
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "videoId", vid);
    sb_jw_obj_end(&jw);
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 4096);
    sb_json_t *res = NULL;
    bool ok = sb_innertube_call(&eng->innertube, ep, body.data, 10, &arena, &res, err);
    sb_buf_free(&body);
    sb_arena_free(&arena);
    if (!ok) return false;

    pthread_mutex_lock(&eng->mu);
    like_map_set(&eng->pb.like_cache, vid, sstr);
    pthread_mutex_unlock(&eng->mu);
    engine_broadcast_player(eng);

    sb_jw_t ojw;
    sb_jw_init(&ojw, out, false);
    sb_jw_obj_begin(&ojw);
    sb_jw_kv_str(&ojw, "like", sstr);
    sb_jw_obj_end(&ojw);
    return true;
}

static bool handle_play(sb_engine_t *eng, const sb_json_t *args, bool is_radio,
                        sb_buf_t *out, sb_err_t *err) {
    char video_id[32] = {0};
    char playlist_id[128] = {0};
    char params[256] = {0};
    bool has_vid = false, has_pid = false, has_params = false;
    bool shuffle = false;

    if (!opt_id(args, "videoId", 6, 20, video_id, sizeof(video_id), &has_vid, err)) return false;
    if (!opt_id(args, "playlistId", 2, 100, playlist_id, sizeof(playlist_id), &has_pid, err)) return false;
    if (!has_vid && !has_pid) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "play requires videoId or playlistId");
        return false;
    }
    if (!opt_str(args, "params", 200, params, sizeof(params), &has_params, err)) return false;
    if (!opt_bool(args, "shuffle", false, &shuffle, err)) return false;

    if (is_radio && !has_pid && has_vid) {
        snprintf(playlist_id, sizeof(playlist_id), "RDAMVM%s", video_id);
        has_pid = true;
    }

    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_bool(&jw, "isAudioOnly", true);
    if (has_vid) sb_jw_kv_str(&jw, "videoId", video_id);
    if (has_pid) sb_jw_kv_str(&jw, "playlistId", playlist_id);
    if (has_params) sb_jw_kv_str(&jw, "params", params);
    sb_jw_obj_end(&jw);

    sb_watch_info_t watch;
    memset(&watch, 0, sizeof(watch));
    sb_track_list_init(&watch.queue);

    sb_arena_t arena;
    sb_arena_init(&arena, 32768);
    sb_json_t *data = NULL;
    sb_err_t nerr;
    if (sb_innertube_call(&eng->innertube, "next", body.data, 12, &arena, &data, &nerr) && data) {
        sb_parse_watch_info(data, &watch);
    } else {
        SB_WARN("engine", "InnerTube next failed (%s); falling back to single-track play", nerr.message);
    }
    sb_buf_free(&body);
    sb_arena_free(&arena);

    if (watch.queue.len == 0 && has_vid) {
        sb_track_t fb;
        if (!sb_offline_cached_track(eng->offline, video_id, &fb)) {
            (void)sb_track_minimal(&fb, video_id, playlist_id, params);
        }
        (void)sb_track_list_push_take(&watch.queue, &fb);
    }

    bool ok = engine_start_queue(eng, &watch.queue, video_id, watch.continuation,
                                 shuffle, watch.like_status, out, err);
    sb_watch_info_free(&watch);
    return ok;
}

static bool handle_queue_add(sb_engine_t *eng, const sb_json_t *args,
                             sb_buf_t *out, sb_err_t *err) {
    char video_id[32] = {0};
    char playlist_id[128] = {0};
    bool has_vid = false, has_pid = false;
    if (!opt_id(args, "videoId", 6, 20, video_id, sizeof(video_id), &has_vid, err)) return false;
    if (!opt_id(args, "playlistId", 2, 100, playlist_id, sizeof(playlist_id), &has_pid, err)) return false;
    if (!has_vid && !has_pid) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "queue.add requires videoId or playlistId");
        return false;
    }

    sb_queue_add_mode_t mode = SB_QADD_END;
    const sb_json_t *mv = args ? sb_json_obj_get(args, "mode") : NULL;
    if (mv && mv->type != SB_JSON_NULL) {
        const char *ms = NULL;
        if (!sb_json_as_str(mv, &ms, NULL) || !sb_queue_add_mode_parse(ms, &mode)) {
            sb_err_set(err, SB_ERR_BAD_ARGS, "mode");
            return false;
        }
    }

    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    if (has_vid) {
        sb_jw_key(&jw, "videoIds");
        sb_jw_arr_begin(&jw);
        sb_jw_str(&jw, video_id);
        sb_jw_arr_end(&jw);
    }
    if (has_pid) sb_jw_kv_str(&jw, "playlistId", playlist_id);
    sb_jw_obj_end(&jw);

    sb_arena_t arena;
    sb_arena_init(&arena, 16384);
    sb_json_t *res = NULL;
    bool ok = sb_innertube_call(&eng->innertube, "music/get_queue", body.data, 15, &arena, &res, err);
    sb_buf_free(&body);
    if (!ok || !res) {
        sb_arena_free(&arena);
        return false;
    }

    sb_track_list_t entries;
    sb_parse_queue_entries(res, &entries);
    sb_arena_free(&arena);

    pthread_mutex_lock(&eng->mu);
    like_map_cache_tracks(&eng->pb.like_cache, &entries);
    size_t added = sb_queue_add(&eng->queue, &entries, mode);
    pthread_mutex_unlock(&eng->mu);
    sb_track_list_free(&entries);

    if (added > 0) engine_broadcast_queue_changed(eng);

    sb_jw_t ojw;
    sb_jw_init(&ojw, out, false);
    sb_jw_obj_begin(&ojw);
    sb_jw_kv_u64(&ojw, "added", added);
    sb_jw_obj_end(&ojw);
    return true;
}

static bool engine_handle_queue_more(sb_engine_t *eng, size_t *added_out, sb_err_t *err) {
    if (added_out) *added_out = 0;

    pthread_mutex_lock(&eng->mu);
    char *cont = eng->queue.continuation ? xstrdup(eng->queue.continuation) : NULL;
    pthread_mutex_unlock(&eng->mu);

    if (!cont || !cont[0]) {
        free(cont);
        return true;
    }

    sb_buf_t body;
    sb_buf_init(&body);
    sb_jw_t jw;
    sb_jw_init(&jw, &body, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "continuation", cont);
    sb_jw_kv_bool(&jw, "isAudioOnly", true);
    sb_jw_obj_end(&jw);
    free(cont);

    sb_arena_t arena;
    sb_arena_init(&arena, 32768);
    sb_json_t *data = NULL;
    bool ok = sb_innertube_call(&eng->innertube, "next", body.data, 15, &arena, &data, err);
    sb_buf_free(&body);
    if (!ok || !data) {
        sb_arena_free(&arena);
        return false;
    }

    sb_track_list_t entries;
    sb_buf_t next_cont;
    sb_buf_init(&next_cont);
    sb_parse_queue_page(data, &entries, &next_cont);
    sb_arena_free(&arena);

    size_t added = entries.len;
    pthread_mutex_lock(&eng->mu);
    like_map_cache_tracks(&eng->pb.like_cache, &entries);
    (void)sb_queue_add(&eng->queue, &entries, SB_QADD_END);
    sb_queue_set_continuation(&eng->queue, next_cont.data ? next_cont.data : "");
    pthread_mutex_unlock(&eng->mu);

    sb_track_list_free(&entries);
    sb_buf_free(&next_cont);
    engine_broadcast_queue(eng);
    engine_broadcast_player(eng);
    if (added_out) *added_out = added;
    return true;
}

static void extend_tracks_from_json(sb_track_list_t *out, const sb_json_t *val) {
    const sb_json_t *arr = sb_json_obj_get(val, "tracks");
    if (!arr || arr->type != SB_JSON_ARR) return;
    for (size_t i = 0; i < arr->u.arr.len; i++) {
        sb_track_t t;
        if (sb_track_from_json(arr->u.arr.items[i], &t)) {
            (void)sb_track_list_push_take(out, &t);
        }
    }
}

static bool handle_offline_pin(sb_engine_t *eng, const sb_json_t *args,
                               sb_buf_t *out, sb_err_t *err) {
    char vid[32] = {0};
    char cid[160] = {0};
    bool has_vid = false, has_cid = false;
    if (!opt_id(args, "videoId", 6, 20, vid, sizeof(vid), &has_vid, err)) return false;
    if (!opt_id(args, "collectionId", 1, 128, cid, sizeof(cid), &has_cid, err)) return false;

    if (has_cid) {
        char kind[48] = {0};
        char title[280] = {0};
        char subtitle[280] = {0};
        char thumb[2060] = {0};
        char playlist_id[128] = {0};
        bool hk = false, ht = false, hs = false, hth = false, hpl = false;

        if (!opt_str(args, "kind", 32, kind, sizeof(kind), &hk, err)) return false;
        if (!hk) {
            snprintf(kind, sizeof(kind), "%s",
                     (strcmp(cid, "liked") == 0 || strcmp(cid, "LM") == 0) ? "liked" : "playlist");
        }
        if (!opt_str(args, "title", 256, title, sizeof(title), &ht, err)) return false;
        if (!opt_str(args, "subtitle", 256, subtitle, sizeof(subtitle), &hs, err)) return false;
        if (!opt_str(args, "thumb", 2048, thumb, sizeof(thumb), &hth, err)) return false;
        if (!opt_id(args, "playlistId", 2, 100, playlist_id, sizeof(playlist_id), &hpl, err)) return false;

        sb_track_list_t tracks;
        sb_track_list_init(&tracks);
        const sb_json_t *tarr = args ? sb_json_obj_get(args, "tracks") : NULL;
        if (tarr && tarr->type == SB_JSON_ARR) {
            if (tarr->u.arr.len > 2000) {
                sb_track_list_free(&tracks);
                sb_err_set(err, SB_ERR_BAD_ARGS, "too many tracks");
                return false;
            }
            for (size_t i = 0; i < tarr->u.arr.len; i++) {
                sb_track_t t;
                if (sb_track_from_json(tarr->u.arr.items[i], &t)) {
                    (void)sb_track_list_push_take(&tracks, &t);
                }
            }
        }

        if (tracks.len == 0) {
            if (strcmp(cid, "liked") == 0 || strcmp(kind, "liked") == 0) {
                sb_buf_t ljson;
                sb_buf_init(&ljson);
                if (!handle_library(eng, SB_LIB_SONGS, &ljson, err)) {
                    sb_buf_free(&ljson);
                    sb_track_list_free(&tracks);
                    return false;
                }
                sb_arena_t la;
                sb_arena_init(&la, 16384);
                sb_json_t *lv = sb_json_parse(&la, ljson.data, ljson.len, NULL, 0);
                if (lv) extend_tracks_from_json(&tracks, lv);
                sb_arena_free(&la);
                sb_buf_free(&ljson);
                if (!title[0]) snprintf(title, sizeof(title), "Liked Songs");
                if (!playlist_id[0]) snprintf(playlist_id, sizeof(playlist_id), "LM");
                snprintf(kind, sizeof(kind), "liked");
            } else {
                sb_buf_t bjson;
                sb_buf_init(&bjson);
                if (!handle_browse(eng, cid, NULL, &bjson, err)) {
                    sb_buf_free(&bjson);
                    sb_track_list_free(&tracks);
                    return false;
                }
                char cont[1024] = {0};
                sb_arena_t ba;
                sb_arena_init(&ba, 16384);
                sb_json_t *bv = sb_json_parse(&ba, bjson.data, bjson.len, NULL, 0);
                if (bv) {
                    const char *s = sb_json_str(sb_json_obj_get(bv, "title"), "");
                    if (!title[0] && s[0]) snprintf(title, sizeof(title), "%s", s);
                    s = sb_json_str(sb_json_obj_get(bv, "author"), "");
                    if (!s[0]) s = sb_json_str(sb_json_obj_get(bv, "subtitle"), "");
                    if (!subtitle[0] && s[0]) snprintf(subtitle, sizeof(subtitle), "%s", s);
                    s = sb_json_str(sb_json_obj_get(bv, "thumb"), "");
                    if (!thumb[0] && s[0]) snprintf(thumb, sizeof(thumb), "%s", s);
                    s = sb_json_str(sb_json_obj_get(bv, "playlistId"), "");
                    if (!playlist_id[0] && s[0]) snprintf(playlist_id, sizeof(playlist_id), "%s", s);
                    s = sb_json_str(sb_json_obj_get(bv, "kind"), "");
                    if (s[0]) snprintf(kind, sizeof(kind), "%s", s);
                    extend_tracks_from_json(&tracks, bv);
                    snprintf(cont, sizeof(cont), "%s", sb_json_str(sb_json_obj_get(bv, "continuation"), ""));
                }
                sb_arena_free(&ba);
                sb_buf_free(&bjson);

                uint64_t deadline = sb_now_ms() + 20000ULL;
                for (int page = 0; page < 20 && cont[0] && sb_now_ms() < deadline; page++) {
                    sb_buf_t mjson;
                    sb_buf_init(&mjson);
                    sb_err_t merr;
                    if (!handle_browse(eng, cid, cont, &mjson, &merr)) {
                        sb_buf_free(&mjson);
                        break;
                    }
                    size_t before = tracks.len;
                    cont[0] = '\0';
                    sb_arena_t ma;
                    sb_arena_init(&ma, 16384);
                    sb_json_t *mv = sb_json_parse(&ma, mjson.data, mjson.len, NULL, 0);
                    if (mv) {
                        extend_tracks_from_json(&tracks, mv);
                        snprintf(cont, sizeof(cont), "%s", sb_json_str(sb_json_obj_get(mv, "continuation"), ""));
                    }
                    sb_arena_free(&ma);
                    sb_buf_free(&mjson);
                    if (tracks.len == before) break;
                }
            }
        }

        if (tracks.len == 0) {
            sb_track_list_free(&tracks);
            sb_err_set(err, SB_ERR_PAGE_ERROR, "no tracks found to cache offline");
            return false;
        }
        if (!title[0]) snprintf(title, sizeof(title), "%s", cid);

        sb_offline_collection_t col;
        memset(&col, 0, sizeof(col));
        col.id = cid;
        col.kind = kind;
        col.title = title;
        col.subtitle = subtitle;
        col.thumb = thumb;
        col.playlist_id = playlist_id;

        bool ok = sb_offline_pin_collection(eng->offline, &col, &tracks, out, err);
        sb_track_list_free(&tracks);
        return ok;
    }

    if (has_vid) {
        sb_track_t track;
        memset(&track, 0, sizeof(track));
        const sb_json_t *tv = args ? sb_json_obj_get(args, "track") : NULL;
        if (!tv || !sb_track_from_json(tv, &track)) {
            bool found = false;
            pthread_mutex_lock(&eng->mu);
            for (size_t i = 0; i < eng->queue.items.len; i++) {
                if (eng->queue.items.items[i].video_id &&
                    strcmp(eng->queue.items.items[i].video_id, vid) == 0) {
                    found = sb_track_clone(&eng->queue.items.items[i], &track);
                    break;
                }
            }
            pthread_mutex_unlock(&eng->mu);
            if (!found) (void)sb_track_minimal(&track, vid, "", "");
        }
        bool ok = sb_offline_pin_track(eng->offline, &track, out, err);
        sb_track_free(&track);
        return ok;
    }

    sb_err_set(err, SB_ERR_BAD_ARGS, "offline.pin requires videoId or collectionId");
    return false;
}

typedef struct {
    char browser[512];
    atomic_bool cancel;
} signin_ctx_t;

static void worker_signin(sb_engine_t *eng, void *raw) {
    signin_ctx_t *sc = raw;
    char temp_dir[SB_PATH_MAX];
    snprintf(temp_dir, sizeof(temp_dir), "%.1000s/login-tmp", eng->paths.runtime_dir);

    sb_session_t sess;
    sb_session_init(&sess);
    sb_err_t err;
    sb_err_clear(&err);
    bool ok = sb_auth_run_oauth_login(sc->browser, temp_dir, &sc->cancel,
                                      eng->tuning.signin_max_seconds * 1000ULL, &sess, &err);

    pthread_mutex_lock(&eng->mu);
    if (eng->signin_cancel == &sc->cancel) eng->signin_cancel = NULL;
    bool has_player = (eng->player != NULL);
    pthread_mutex_unlock(&eng->mu);

    if (ok) {
        sb_err_t serr;
        if (!sb_auth_replace_session(eng->auth, &sess, &serr)) {
            SB_WARN("engine", "failed to save login session: %s", serr.message);
        } else {
            size_t upd = 0;
            (void)sb_auth_rotate_cookies(eng->auth, eng->http, &upd, NULL);
            refresh_account_from_store(eng, true);
        }
    } else {
        SB_WARN("engine", "sign-in did not complete: %s", err.message);
    }
    sb_session_free(&sess);
    free(sc);

    if (!atomic_load_explicit(&eng->shutting_down, memory_order_acquire)) {
        engine_set_status(eng, has_player ? SB_ENGINE_READY : SB_ENGINE_STOPPED);
    }
}

/* ---------- Full RPC execution (used both synchronously & from async worker) ---------- */

static bool engine_execute_op(sb_engine_t *eng, const char *op, const sb_json_t *args,
                              sb_buf_t *out, sb_err_t *err) {
    bool rewrite_art = (strcmp(op, "search") == 0 || strcmp(op, "browse") == 0 ||
                        strcmp(op, "home") == 0 || strcmp(op, "library") == 0 ||
                        strcmp(op, "account.info") == 0);
    bool ok = false;

    if (strcmp(op, "hello") == 0) {
        sb_buf_t off_json;
        sb_buf_init(&off_json);
        (void)sb_offline_snapshot_json(eng->offline, &off_json);

        sb_buf_t pjson, qjson;
        sb_buf_init(&pjson);
        sb_buf_init(&qjson);

        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        pthread_mutex_lock(&eng->mu);
        format_player_locked(eng, &pjson, NULL);
        format_queue_locked(eng, &qjson);

        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "artBaseUrl", eng->art ? sb_art_base_url(eng->art) : "");
        sb_jw_key(&jw, "engine");
        write_engine_snap_locked(eng, &jw);
        sb_jw_key(&jw, "account");
        write_account_snap_locked(eng, &jw);
        sb_jw_key(&jw, "channels");
        write_channels_locked(eng, &jw);
        sb_jw_key(&jw, "player");
        sb_jw_raw(&jw, pjson.data ? pjson.data : "{}", pjson.len ? pjson.len : 2);
        sb_jw_key(&jw, "queue");
        sb_jw_raw(&jw, qjson.data ? qjson.data : "{}", qjson.len ? qjson.len : 2);
        sb_jw_key(&jw, "offline");
        sb_jw_raw(&jw, off_json.data ? off_json.data : "{}", off_json.len ? off_json.len : 2);
        sb_jw_obj_end(&jw);
        pthread_mutex_unlock(&eng->mu);

        sb_buf_free(&pjson);
        sb_buf_free(&qjson);
        sb_buf_free(&off_json);
        ok = true;
    } else if (strcmp(op, "engine.start") == 0) {
        ok = engine_start(eng, out, err);
    } else if (strcmp(op, "engine.stop") == 0) {
        sb_engine_stop_sync(eng);
        sb_buf_append_str(out, "{\"stopped\":true}");
        ok = true;
    } else if (strcmp(op, "engine.restart") == 0) {
        sb_engine_stop_sync(eng);
        ok = engine_start(eng, out, err);
    } else if (strcmp(op, "signin.begin") == 0) {
        char configured[256];
        pthread_mutex_lock(&eng->mu);
        snprintf(configured, sizeof(configured), "%s", eng->start_cfg.browser);
        pthread_mutex_unlock(&eng->mu);

        char browser[512];
        if (!sb_pick_browser(configured[0] ? configured : NULL, browser, sizeof(browser))) {
            sb_err_set(err, SB_ERR_BROWSER_MISSING,
                       "no Chromium-family browser found for one-shot login popup");
            return false;
        }
        signin_ctx_t *sc = calloc(1, sizeof(*sc));
        if (!sc) {
            sb_err_set(err, SB_ERR_INTERNAL, "out of memory");
            return false;
        }
        snprintf(sc->browser, sizeof(sc->browser), "%s", browser);
        atomic_init(&sc->cancel, false);

        pthread_mutex_lock(&eng->mu);
        if (eng->signin_cancel) {
            atomic_store_explicit(eng->signin_cancel, true, memory_order_release);
        }
        eng->signin_cancel = &sc->cancel;
        pthread_mutex_unlock(&eng->mu);

        engine_set_status(eng, SB_ENGINE_SIGNIN);
        if (!spawn_worker(eng, worker_signin, sc)) {
            pthread_mutex_lock(&eng->mu);
            if (eng->signin_cancel == &sc->cancel) eng->signin_cancel = NULL;
            pthread_mutex_unlock(&eng->mu);
            free(sc);
            sb_err_set(err, SB_ERR_INTERNAL, "failed to spawn signin worker");
            return false;
        }
        sb_buf_append_str(out, "{\"started\":true}");
        ok = true;
    } else if (strcmp(op, "signin.cancel") == 0) {
        pthread_mutex_lock(&eng->mu);
        if (eng->signin_cancel) {
            atomic_store_explicit(eng->signin_cancel, true, memory_order_release);
            eng->signin_cancel = NULL;
        }
        pthread_mutex_unlock(&eng->mu);
        sb_buf_append_str(out, "{\"cancelled\":true}");
        ok = true;
    } else if (strcmp(op, "account.list") == 0) {
        if (!sb_auth_is_signed_in(eng->auth)) {
            sb_buf_append_str(out, "{\"accounts\":[]}");
            ok = true;
        } else {
            sb_arena_t arena;
            sb_arena_init(&arena, 16384);
            sb_json_t *data = NULL;
            if (sb_innertube_get_account_switcher(&eng->innertube, 10, &arena, &data, err) && data) {
                sb_account_channel_t *list = NULL;
                size_t count = sb_parse_account_channels(data, &list);
                char *pid = sb_auth_get_page_id(eng->auth);
                store_and_emit_channels(eng, list, count, pid ? pid : "");
                free(pid);

                sb_jw_t jw;
                sb_jw_init(&jw, out, false);
                sb_jw_obj_begin(&jw);
                sb_jw_key(&jw, "accounts");
                pthread_mutex_lock(&eng->mu);
                write_channels_locked(eng, &jw);
                pthread_mutex_unlock(&eng->mu);
                sb_jw_obj_end(&jw);
                ok = true;
            }
            sb_arena_free(&arena);
        }
    } else if (strcmp(op, "account.select") == 0) {
        char page_id[160] = {0};
        bool has_pid = false;
        if (!opt_str(args, "pageId", 128, page_id, sizeof(page_id), &has_pid, err)) return false;
        if (!sb_auth_set_page_id(eng->auth, has_pid ? page_id : NULL, err)) return false;
        reset_after_account_change(eng);
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        pthread_mutex_lock(&eng->mu);
        write_account_snap_locked(eng, &jw);
        pthread_mutex_unlock(&eng->mu);
        ok = true;
    } else if (strcmp(op, "signout") == 0 || strcmp(op, "profile.erase") == 0) {
        if (!sb_auth_clear(eng->auth, err)) return false;
        reset_after_account_change(eng);
        sb_buf_append_str(out, strcmp(op, "signout") == 0 ? "{\"signedOut\":true}" : "{\"erased\":true}");
        ok = true;
    } else if (strcmp(op, "account.info") == 0) {
        if (!require_signed_in(eng, "sign in required", err)) return false;
        sb_arena_t arena;
        sb_arena_init(&arena, 16384);
        sb_json_t *res = NULL;
        if (sb_innertube_call(&eng->innertube, "account/account_menu", "{}", 10, &arena, &res, err) && res) {
            ok = sb_parse_account_info(res, out);
        }
        sb_arena_free(&arena);
    } else if (strcmp(op, "art") == 0) {
        char url[2060];
        if (!req_str(args, "url", 2048, url, sizeof(url), err)) return false;
        char path[SB_PATH_MAX];
        if (!sb_art_fetch_to_disk(eng->art, url, path, sizeof(path), err)) return false;
        sb_buf_t furl;
        sb_buf_init(&furl);
        sb_buf_appendf(&furl, "file://%s", path);
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "path", path);
        sb_jw_kv_str(&jw, "url", furl.data ? furl.data : "");
        sb_jw_obj_end(&jw);
        sb_buf_free(&furl);
        ok = true;
    } else if (strcmp(op, "cache.clear") == 0) {
        uint64_t removed = 0;
        if (!sb_art_clear(eng->art, &removed, err)) return false;
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_u64(&jw, "removed", removed);
        sb_jw_obj_end(&jw);
        ok = true;
    } else if (strcmp(op, "start.set") == 0) {
        sb_start_config_t cfg;
        sb_start_config_init(&cfg);
        if (args && args->type == SB_JSON_OBJ) sb_start_config_from_json(args, &cfg);
        uint64_t max_mb = cfg.offline_max_mb;
        pthread_mutex_lock(&eng->mu);
        if (cfg.has_start_volume) eng->pb.volume = cfg.start_volume;
        eng->start_cfg = cfg;
        eng->start_cfg_received = true;
        pthread_mutex_unlock(&eng->mu);
        engine_sync_player_settings(eng);
        sb_offline_set_max_bytes(eng->offline, max_mb * 1024ULL * 1024ULL);
        maybe_trigger_auto_resume(eng);
        sb_buf_append_str(out, "{\"saved\":true}");
        ok = true;
    } else if (strcmp(op, "audio.move") == 0) {
        char sink[280];
        if (!validate_sink(args, sink, sizeof(sink), err)) return false;
        size_t moved = 0;
        if (!sb_audio_move_streams((uint32_t)getpid(), sink, &moved, err)) return false;
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_u64(&jw, "moved", moved);
        sb_jw_kv_str(&jw, "sink", sink);
        sb_jw_obj_end(&jw);
        ok = true;
    } else if (strcmp(op, "eq.set") == 0) {
        sb_eq_config_t eq;
        sb_eq_config_init(&eq);
        if (!args || !sb_eq_config_from_json(args, &eq)) {
            sb_err_set(err, SB_ERR_BAD_ARGS, "eq");
            return false;
        }
        pthread_mutex_lock(&eng->mu);
        eng->pb.eq = eq;
        sb_player_t *p = eng->player;
        pthread_mutex_unlock(&eng->mu);
        if (p) (void)sb_player_set_eq(p, &eq);
        engine_save_playback_state(eng);
        sb_buf_append_str(out, "{\"applied\":true,\"built\":true}");
        ok = true;
    } else if (strcmp(op, "state") == 0) {
        pthread_mutex_lock(&eng->mu);
        format_player_locked(eng, out, NULL);
        pthread_mutex_unlock(&eng->mu);
        ok = true;
    } else if (strcmp(op, "transport") == 0) {
        char act_s[32];
        sb_transport_t act;
        if (!req_str(args, "action", 30, act_s, sizeof(act_s), err) || !sb_transport_parse(act_s, &act)) {
            sb_err_set(err, SB_ERR_BAD_ARGS, "action");
            return false;
        }
        if (!engine_handle_transport(eng, act, err)) return false;
        sb_buf_append_str(out, "{\"ok\":true}");
        ok = true;
    } else if (strcmp(op, "seek") == 0) {
        double secs = 0.0;
        if (!req_f64(args, "seconds", 0.0, 86400.0, &secs, err)) return false;
        if (!engine_seek_to(eng, secs, err)) return false;
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_f64(&jw, "seconds", secs);
        sb_jw_obj_end(&jw);
        ok = true;
    } else if (strcmp(op, "volume") == 0) {
        size_t lvl = 0;
        if (!req_usize(args, "level", 100, &lvl, err)) return false;
        if (!engine_set_volume(eng, (uint8_t)lvl, err)) return false;
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_u64(&jw, "volume", lvl);
        sb_jw_obj_end(&jw);
        ok = true;
    } else if (strcmp(op, "mute") == 0) {
        bool muted = false;
        if (!req_bool(args, "muted", &muted, err)) return false;
        pthread_mutex_lock(&eng->mu);
        sb_player_t *p = eng->player;
        if (!p) {
            pthread_mutex_unlock(&eng->mu);
            sb_err_set(err, SB_ERR_ENGINE_STOPPED, "native audio engine is stopped");
            return false;
        }
        eng->pb.muted = muted;
        pthread_mutex_unlock(&eng->mu);
        (void)sb_player_set_muted(p, muted);
        engine_broadcast_player(eng);
        engine_save_playback_state(eng);
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_bool(&jw, "muted", muted);
        sb_jw_obj_end(&jw);
        ok = true;
    } else if (strcmp(op, "repeat") == 0) {
        char ms[32];
        sb_repeat_mode_t mode;
        if (!req_str(args, "mode", 20, ms, sizeof(ms), err) || !sb_repeat_mode_parse(ms, &mode)) {
            sb_err_set(err, SB_ERR_BAD_ARGS, "mode");
            return false;
        }
        pthread_mutex_lock(&eng->mu);
        eng->pb.repeat = mode;
        pthread_mutex_unlock(&eng->mu);
        engine_invalidate_prefetch(eng);
        engine_broadcast_player(eng);
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "repeat", sb_repeat_mode_str(mode));
        sb_jw_obj_end(&jw);
        ok = true;
    } else if (strcmp(op, "shuffle") == 0) {
        bool changed = false;
        pthread_mutex_lock(&eng->mu);
        if (eng->queue.items.len > 2) {
            sb_queue_shuffle_tail(&eng->queue, sb_now_ms());
            eng->pb.shuffled = true;
            changed = true;
        }
        pthread_mutex_unlock(&eng->mu);
        if (changed) engine_broadcast_queue_changed(eng);
        sb_buf_append_str(out, "{\"shuffled\":true}");
        ok = true;
    } else if (strcmp(op, "play") == 0 || strcmp(op, "radio") == 0) {
        ok = handle_play(eng, args, strcmp(op, "radio") == 0, out, err);
    } else if (strcmp(op, "search") == 0) {
        char cont[1040] = {0};
        char q[256] = {0};
        bool has_cont = false, has_q = false;
        if (!opt_str(args, "continuation", 1024, cont, sizeof(cont), &has_cont, err)) return false;
        if (has_cont) {
            if (!opt_str(args, "q", 200, q, sizeof(q), &has_q, err)) return false;
        } else {
            if (!req_str(args, "q", 200, q, sizeof(q), err)) return false;
        }
        bool has_filter = false;
        sb_search_filter_t filter = SB_SEARCH_SONGS;
        const sb_json_t *fv = args ? sb_json_obj_get(args, "filter") : NULL;
        if (fv && fv->type != SB_JSON_NULL) {
            const char *fs = NULL;
            if (sb_json_as_str(fv, &fs, NULL) && fs && fs[0]) {
                if (!sb_search_filter_parse(fs, &filter)) {
                    sb_err_set(err, SB_ERR_BAD_ARGS, "filter");
                    return false;
                }
                has_filter = true;
            }
        }
        ok = handle_search(eng, q, has_filter, filter, has_cont ? cont : NULL, out, err);
    } else if (strcmp(op, "suggest") == 0) {
        char q[256];
        if (!req_str(args, "q", 200, q, sizeof(q), err)) return false;
        ok = handle_suggest(eng, q, out, err);
    } else if (strcmp(op, "browse") == 0) {
        char id[160], cont[1040] = {0};
        bool has_cont = false;
        if (!req_id(args, "id", 1, 128, id, sizeof(id), err)) return false;
        if (!opt_str(args, "continuation", 1024, cont, sizeof(cont), &has_cont, err)) return false;
        ok = handle_browse(eng, id, has_cont ? cont : NULL, out, err);
    } else if (strcmp(op, "home") == 0) {
        ok = handle_browse(eng, "FEmusic_home", NULL, out, err);
    } else if (strcmp(op, "library") == 0) {
        char ss[32];
        sb_library_section_t sec;
        if (!req_str(args, "section", 24, ss, sizeof(ss), err) || !sb_library_section_parse(ss, &sec)) {
            sb_err_set(err, SB_ERR_BAD_ARGS, "section");
            return false;
        }
        ok = handle_library(eng, sec, out, err);
    } else if (strcmp(op, "lyrics") == 0) {
        char vid[32];
        if (!req_id(args, "videoId", 6, 20, vid, sizeof(vid), err)) return false;
        ok = handle_lyrics(eng, vid, out, err);
    } else if (strcmp(op, "queue") == 0) {
        pthread_mutex_lock(&eng->mu);
        format_queue_locked(eng, out);
        pthread_mutex_unlock(&eng->mu);
        ok = true;
    } else if (strcmp(op, "queue.add") == 0) {
        ok = handle_queue_add(eng, args, out, err);
    } else if (strcmp(op, "queue.move") == 0) {
        size_t from = 0, to = 0;
        if (!req_usize(args, "from", 10000, &from, err) ||
            !req_usize(args, "to", 10000, &to, err)) return false;
        bool moved = false;
        pthread_mutex_lock(&eng->mu);
        ok = sb_queue_move(&eng->queue, from, to, &moved, err);
        pthread_mutex_unlock(&eng->mu);
        if (!ok) return false;
        if (moved) engine_broadcast_queue_changed(eng);
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_bool(&jw, "moved", moved);
        sb_jw_obj_end(&jw);
    } else if (strcmp(op, "queue.remove") == 0) {
        size_t idx = 0;
        if (!req_usize(args, "index", 10000, &idx, err)) return false;
        pthread_mutex_lock(&eng->mu);
        ok = sb_queue_remove(&eng->queue, idx, err);
        pthread_mutex_unlock(&eng->mu);
        if (!ok) return false;
        engine_broadcast_queue_changed(eng);
        sb_buf_append_str(out, "{\"removed\":true}");
    } else if (strcmp(op, "queue.jump") == 0) {
        size_t idx = 0;
        if (!req_usize(args, "index", 10000, &idx, err)) return false;
        if (!engine_play_index_at(eng, idx, 0.0, err)) return false;
        sb_buf_append_str(out, "{\"jumped\":true}");
        ok = true;
    } else if (strcmp(op, "queue.more") == 0) {
        size_t added = 0;
        if (!engine_handle_queue_more(eng, &added, err)) return false;
        sb_jw_t jw;
        sb_jw_init(&jw, out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_u64(&jw, "added", added);
        sb_jw_obj_end(&jw);
        ok = true;
    } else if (strcmp(op, "like") == 0) {
        char vid[32], ls[32];
        sb_like_status_t lst;
        if (!req_id(args, "videoId", 6, 20, vid, sizeof(vid), err)) return false;
        if (!req_str(args, "status", 24, ls, sizeof(ls), err) || !sb_like_status_parse(ls, &lst)) {
            sb_err_set(err, SB_ERR_BAD_ARGS, "status");
            return false;
        }
        ok = handle_like(eng, vid, lst, out, err);
    } else if (strcmp(op, "playlist.create") == 0) {
        if (!require_signed_in(eng, "sign in required", err)) return false;
        char title[180];
        if (!req_str(args, "title", 150, title, sizeof(title), err)) return false;
        sb_buf_t body;
        sb_buf_init(&body);
        sb_jw_t jw;
        sb_jw_init(&jw, &body, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "title", title);
        sb_jw_kv_str(&jw, "privacyStatus", "PRIVATE");
        const sb_json_t *vids = args ? sb_json_obj_get(args, "videoIds") : NULL;
        if (vids && vids->type == SB_JSON_ARR) {
            if (vids->u.arr.len > 50) {
                sb_buf_free(&body);
                sb_err_set(err, SB_ERR_BAD_ARGS, "too many videoIds");
                return false;
            }
            if (vids->u.arr.len > 0) {
                sb_jw_key(&jw, "videoIds");
                sb_jw_arr_begin(&jw);
                for (size_t i = 0; i < vids->u.arr.len; i++) {
                    const char *s = NULL;
                    if (!sb_json_as_str(vids->u.arr.items[i], &s, NULL) || !s ||
                        !validate_id_str(s, 6, 20, "videoId", err)) {
                        sb_buf_free(&body);
                        return false;
                    }
                    sb_jw_str(&jw, s);
                }
                sb_jw_arr_end(&jw);
            }
        }
        sb_jw_obj_end(&jw);

        sb_arena_t arena;
        sb_arena_init(&arena, 4096);
        sb_json_t *res = NULL;
        if (sb_innertube_call(&eng->innertube, "playlist/create", body.data, 15, &arena, &res, err) && res) {
            const char *pid = NULL;
            if (sb_json_as_str(sb_json_obj_get(res, "playlistId"), &pid, NULL) && pid && pid[0]) {
                sb_jw_t ojw;
                sb_jw_init(&ojw, out, false);
                sb_jw_obj_begin(&ojw);
                sb_jw_kv_str(&ojw, "playlistId", pid);
                sb_jw_obj_end(&ojw);
                ok = true;
            } else {
                sb_err_set(err, SB_ERR_PAGE_ERROR, "playlist creation failed");
            }
        }
        sb_buf_free(&body);
        sb_arena_free(&arena);
    } else if (strcmp(op, "playlist.options") == 0) {
        if (!require_signed_in(eng, "sign in required", err)) return false;
        char vid[32];
        if (!req_id(args, "videoId", 6, 20, vid, sizeof(vid), err)) return false;
        sb_buf_t body;
        sb_buf_init(&body);
        sb_jw_t jw;
        sb_jw_init(&jw, &body, false);
        sb_jw_obj_begin(&jw);
        sb_jw_key(&jw, "videoIds");
        sb_jw_arr_begin(&jw);
        sb_jw_str(&jw, vid);
        sb_jw_arr_end(&jw);
        sb_jw_kv_bool(&jw, "excludeWatchLater", false);
        sb_jw_obj_end(&jw);

        sb_arena_t arena;
        sb_arena_init(&arena, 16384);
        sb_json_t *res = NULL;
        if (sb_innertube_call(&eng->innertube, "playlist/get_add_to_playlist",
                             body.data, 15, &arena, &res, err) && res) {
            ok = sb_parse_add_to_playlist(res, out);
        }
        sb_buf_free(&body);
        sb_arena_free(&arena);
    } else if (strcmp(op, "playlist.add") == 0) {
        if (!require_signed_in(eng, "sign in required", err)) return false;
        char pid[128], vid[32];
        bool force = false;
        if (!req_id(args, "playlistId", 2, 100, pid, sizeof(pid), err)) return false;
        if (!req_id(args, "videoId", 6, 20, vid, sizeof(vid), err)) return false;
        if (!opt_bool(args, "force", false, &force, err)) return false;

        sb_buf_t body;
        sb_buf_init(&body);
        sb_jw_t jw;
        sb_jw_init(&jw, &body, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "playlistId", pid);
        sb_jw_key(&jw, "actions");
        sb_jw_arr_begin(&jw);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "action", "ACTION_ADD_VIDEO");
        sb_jw_kv_str(&jw, "addedVideoId", vid);
        sb_jw_kv_str(&jw, "dedupeOption", force ? "DEDUPE_OPTION_SKIP" : "DEDUPE_OPTION_CHECK");
        sb_jw_obj_end(&jw);
        sb_jw_arr_end(&jw);
        sb_jw_obj_end(&jw);

        sb_arena_t arena;
        sb_arena_init(&arena, 8192);
        sb_json_t *res = NULL;
        if (sb_innertube_call(&eng->innertube, "browse/edit_playlist", body.data, 15, &arena, &res, err) && res) {
            const char *er = sb_parse_playlist_edit_result(res);
            if (strcmp(er, "added") == 0) {
                sb_buf_append_str(out, "{\"added\":true}");
                ok = true;
            } else if (strcmp(er, "duplicate") == 0) {
                sb_buf_append_str(out, "{\"added\":false,\"duplicate\":true}");
                ok = true;
            } else {
                sb_err_set(err, SB_ERR_PAGE_ERROR, "could not add track to playlist");
            }
        }
        sb_buf_free(&body);
        sb_arena_free(&arena);
    } else if (strcmp(op, "offline.status") == 0) {
        ok = sb_offline_snapshot_json(eng->offline, out);
    } else if (strcmp(op, "offline.pin") == 0) {
        ok = handle_offline_pin(eng, args, out, err);
    } else if (strcmp(op, "offline.unpin") == 0) {
        char cid[160] = {0}, vid[32] = {0};
        bool has_cid = false, has_vid = false;
        if (!opt_id(args, "collectionId", 1, 128, cid, sizeof(cid), &has_cid, err)) return false;
        if (!opt_id(args, "videoId", 6, 20, vid, sizeof(vid), &has_vid, err)) return false;
        if (has_cid) ok = sb_offline_unpin_collection(eng->offline, cid, out, err);
        else if (has_vid) ok = sb_offline_unpin_track(eng->offline, vid, out, err);
        else sb_err_set(err, SB_ERR_BAD_ARGS, "offline.unpin requires videoId or collectionId");
    } else if (strcmp(op, "offline.play") == 0) {
        char cid[160] = {0}, vid[32] = {0};
        bool has_cid = false, has_vid = false, shuffle = false;
        if (!opt_id(args, "collectionId", 1, 128, cid, sizeof(cid), &has_cid, err)) return false;
        if (!opt_id(args, "videoId", 6, 20, vid, sizeof(vid), &has_vid, err)) return false;
        if (!opt_bool(args, "shuffle", false, &shuffle, err)) return false;

        sb_track_list_t tracks;
        (void)sb_offline_tracks_for_playback(eng->offline, has_cid ? cid : NULL, &tracks);
        if (tracks.len == 0) {
            sb_track_list_free(&tracks);
            sb_err_set(err, SB_ERR_PAGE_ERROR, "no offline tracks cached");
            return false;
        }
        ok = engine_start_queue(eng, &tracks, has_vid ? vid : "", "", shuffle, NULL, out, err);
        sb_track_list_free(&tracks);
    } else if (strcmp(op, "offline.clear") == 0) {
        ok = sb_offline_clear_all(eng->offline, out, err);
    } else {
        sb_err_set(err, SB_ERR_UNKNOWN_OP, "unknown op: %s", op);
        return false;
    }

    if (ok && rewrite_art) {
        rewrite_json_buf_art(eng, out);
        sb_trim_heap();
    }
    return ok;
}

/* ---------- Async RPC dispatch wrapper ---------- */

typedef struct {
    uint64_t client_id;
    uint64_t req_id;
    char op[64];
    char *args_json;
    size_t args_len;
} async_rpc_t;

static void worker_rpc(sb_engine_t *eng, void *raw) {
    async_rpc_t *r = raw;
    sb_arena_t arena;
    sb_arena_init(&arena, 4096);
    const sb_json_t *args = NULL;
    if (r->args_json && r->args_len > 0) {
        args = sb_json_parse(&arena, r->args_json, r->args_len, NULL, 0);
    }

    sb_buf_t out;
    sb_buf_init(&out);
    sb_err_t err;
    sb_err_clear(&err);

    if (engine_execute_op(eng, r->op, args, &out, &err)) {
        post_rpc_ok(eng, r->client_id, r->req_id, out.data, out.len);
    } else {
        if (err.code == SB_OK) sb_err_set(&err, SB_ERR_INTERNAL, "op failed");
        post_rpc_err(eng, r->client_id, r->req_id, &err);
    }

    sb_buf_free(&out);
    sb_arena_free(&arena);
    free(r->args_json);
    free(r);
}

static bool op_is_fast_sync(const char *op) {
    return strcmp(op, "hello") == 0 ||
           strcmp(op, "state") == 0 ||
           strcmp(op, "queue") == 0 ||
           strcmp(op, "queue.move") == 0 ||
           strcmp(op, "queue.remove") == 0 ||
           strcmp(op, "volume") == 0 ||
           strcmp(op, "mute") == 0 ||
           strcmp(op, "repeat") == 0 ||
           strcmp(op, "shuffle") == 0 ||
           strcmp(op, "seek") == 0 ||
           strcmp(op, "eq.set") == 0 ||
           strcmp(op, "start.set") == 0 ||
           strcmp(op, "signin.begin") == 0 ||
           strcmp(op, "signin.cancel") == 0 ||
           strcmp(op, "offline.status") == 0 ||
           strcmp(op, "offline.unpin") == 0 ||
           strcmp(op, "offline.clear") == 0;
}

int sb_engine_on_rpc(sb_server_t *srv, uint64_t client_id, uint64_t req_id,
                     const char *op, const sb_json_t *args,
                     sb_buf_t *data_out, sb_err_t *err, void *ud) {
    (void)srv;
    sb_engine_t *eng = ud;
    if (!eng || !op) {
        sb_err_set(err, SB_ERR_INTERNAL, "engine unavailable");
        return SB_RPC_ERR;
    }

    if (op_is_fast_sync(op)) {
        return engine_execute_op(eng, op, args, data_out, err) ? SB_RPC_OK : SB_RPC_ERR;
    }

    async_rpc_t *r = calloc(1, sizeof(*r));
    if (!r) {
        sb_err_set(err, SB_ERR_INTERNAL, "out of memory");
        return SB_RPC_ERR;
    }
    r->client_id = client_id;
    r->req_id = req_id;
    snprintf(r->op, sizeof(r->op), "%s", op);
    if (args && args->type == SB_JSON_OBJ) {
        sb_buf_t abuf;
        sb_buf_init(&abuf);
        sb_jw_t jw;
        sb_jw_init(&jw, &abuf, false);
        sb_jw_value(&jw, args);
        r->args_json = abuf.data;
        r->args_len = abuf.len;
    }

    if (!spawn_worker(eng, worker_rpc, r)) {
        free(r->args_json);
        free(r);
        sb_err_set(err, SB_ERR_INTERNAL, "failed to dispatch worker");
        return SB_RPC_ERR;
    }
    return SB_RPC_DEFERRED;
}

/* ---------- Main loop timers & wakeup handler ---------- */

static void on_viz_timer(sb_loop_t *loop, uint64_t timer_id, void *ud) {
    (void)loop;
    (void)timer_id;
    sb_engine_t *eng = ud;
    if (eng->viz_subscribers == 0 || !eng->srv) return;

    pthread_mutex_lock(&eng->mu);
    sb_player_t *p = eng->player;
    bool playing = eng->pb.playing && !eng->pb.buffering;
    pthread_mutex_unlock(&eng->mu);

    sb_viz_tap_t *tap = p ? sb_player_viz_tap(p) : NULL;
    if (tap) sb_viz_tap_set_enabled(tap, playing);

    sb_viz_frame_t frame;
    if (tap) {
        sb_viz_analyzer_tick(&eng->viz_analyzer, tap, &frame);
    } else {
        memset(&frame, 0, sizeof(frame));
    }

    if (sb_viz_frame_is_silent(&frame)) {
        if (eng->viz_sent_zero) return;
        eng->viz_sent_zero = true;
        memset(&frame, 0, sizeof(frame));
    } else {
        eng->viz_sent_zero = false;
    }

    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, false);
    sb_viz_frame_write_json(&jw, &frame);

    if (out.data) sb_server_broadcast(eng->srv, "visualizer", out.data);
    sb_buf_free(&out);
}

void sb_engine_on_viz_change(size_t active_subscribers, void *ud) {
    sb_engine_t *eng = ud;
    if (!eng) return;
    eng->viz_subscribers = active_subscribers;

    if (active_subscribers > 0) {
        if (eng->viz_timer_id == 0) {
            eng->viz_sent_zero = true;
            eng->viz_timer_id = sb_loop_add_timer(eng->loop, 33, 33, on_viz_timer, eng);
        }
    } else {
        if (eng->viz_timer_id != 0) {
            sb_loop_del_timer(eng->loop, eng->viz_timer_id);
            eng->viz_timer_id = 0;
        }
        eng->viz_sent_zero = true;
        pthread_mutex_lock(&eng->mu);
        sb_player_t *p = eng->player;
        pthread_mutex_unlock(&eng->mu);
        if (p) {
            sb_viz_tap_t *tap = sb_player_viz_tap(p);
            if (tap) sb_viz_tap_set_enabled(tap, false);
        }
    }
}

static void on_sweep_timer(sb_loop_t *loop, uint64_t timer_id, void *ud) {
    (void)loop;
    (void)timer_id;
    sb_engine_t *eng = ud;
    sb_ejs_reap_idle(eng->ejs);
    if (sb_http_sweep_idle(eng->http) > 0) {
        sb_trim_heap();
    }
}

static void worker_cookie_rotate(sb_engine_t *eng, void *arg) {
    (void)arg;
    if (sb_auth_is_signed_in(eng->auth)) {
        size_t updated = 0;
        sb_err_t err;
        if (!sb_auth_rotate_cookies(eng->auth, eng->http, &updated, &err)) {
            SB_WARN("engine", "periodic RotateCookies failed: %s", err.message);
        }
    }
}

static void on_rotate_timer(sb_loop_t *loop, uint64_t timer_id, void *ud) {
    (void)loop;
    (void)timer_id;
    sb_engine_t *eng = ud;
    (void)spawn_worker(eng, worker_cookie_rotate, NULL);
}

static void on_loop_wakeup(sb_loop_t *loop, void *ud) {
    (void)loop;
    sb_engine_t *eng = ud;

    /* 1. Drain player events if signaled */
    if (atomic_exchange_explicit(&eng->player_wake_pending, false, memory_order_acq_rel)) {
        pthread_mutex_lock(&eng->mu);
        sb_player_t *p = eng->player;
        pthread_mutex_unlock(&eng->mu);
        if (p) {
            sb_player_event_t ev;
            while (sb_player_pop_event(p, &ev)) {
                handle_player_event(eng, &ev);
            }
        }
    }

    /* 2. Drain posted main-loop actions */
    for (;;) {
        pthread_mutex_lock(&eng->post_mu);
        post_node_t *batch = eng->post_head;
        eng->post_head = eng->post_tail = NULL;
        pthread_mutex_unlock(&eng->post_mu);
        if (!batch) break;

        while (batch) {
            post_node_t *n = batch;
            batch = n->next;

            switch (n->kind) {
                case POST_BROADCAST:
                    if (eng->srv && n->json_payload) {
                        sb_server_broadcast(eng->srv, n->event, n->json_payload);
                    }
                    break;
                case POST_RPC_OK:
                    if (eng->srv) {
                        sb_server_reply_ok(eng->srv, n->client_id, n->req_id,
                                           n->json_payload, n->json_len);
                    }
                    break;
                case POST_RPC_ERR:
                    if (eng->srv) {
                        sb_server_reply_err(eng->srv, n->client_id, n->req_id, &n->err);
                    }
                    break;
                case POST_MPRIS_START:
                    if (eng->mpris_enabled && !eng->mpris) {
                        eng->mpris = sb_mpris_start(eng->loop, on_mpris_cmd, eng);
                    }
                    break;
                case POST_MPRIS_STOP:
                    if (eng->mpris) {
                        sb_mpris_free(eng->mpris);
                        eng->mpris = NULL;
                    }
                    break;
                case POST_MPRIS_UPDATE:
                    if (eng->mpris) {
                        sb_mpris_state_t ms;
                        ms.playing = n->mpris.playing;
                        ms.has_track = n->mpris.has_track;
                        ms.video_id = n->mpris.video_id;
                        ms.title = n->mpris.title;
                        ms.artists = (const char *const *)n->mpris.artists;
                        ms.artist_count = n->mpris.artist_count;
                        ms.album = n->mpris.album;
                        ms.art_url = n->mpris.art_url;
                        ms.position_secs = n->mpris.position_secs;
                        ms.duration_secs = n->mpris.duration_secs;
                        ms.volume = n->mpris.volume;
                        ms.can_next = n->mpris.can_next;
                        ms.can_prev = n->mpris.can_prev;
                        ms.loop_status = n->mpris.loop_status;
                        ms.shuffle = n->mpris.shuffle;
                        sb_mpris_update(eng->mpris, &ms);
                    }
                    break;
                case POST_PLAYER_WAKE:
                    break;
            }
            post_node_free(n);
        }
    }
}

/* ---------- Constructor / Destructor / Daemon entry ---------- */

sb_engine_t *sb_engine_new(sb_loop_t *loop, const sb_paths_t *paths,
                           const sb_tuning_t *tuning, sb_err_t *err) {
    if (!loop || !paths || !tuning) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "null engine init args");
        return NULL;
    }
    if (!sb_paths_ensure_dirs(paths)) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to create swampbox directories");
        return NULL;
    }

    sb_engine_t *eng = calloc(1, sizeof(*eng));
    if (!eng) {
        sb_err_set(err, SB_ERR_INTERNAL, "out of memory");
        return NULL;
    }
    eng->loop = loop;
    eng->paths = *paths;
    eng->tuning = *tuning;
    eng->mpris_enabled = true;
    eng->status = SB_ENGINE_STOPPED;
    eng->viz_sent_zero = true;

    sb_start_config_init(&eng->start_cfg);
    sb_queue_init(&eng->queue);
    sb_eq_config_init(&eng->pb.eq);
    eng->pb.volume = 100;
    eng->pb.at_ms = sb_now_ms();
    sb_viz_analyzer_init(&eng->viz_analyzer);

    pthread_mutex_init(&eng->mu, NULL);
    pthread_mutex_init(&eng->post_mu, NULL);
    pthread_mutex_init(&eng->worker_mu, NULL);
    pthread_cond_init(&eng->worker_cv, NULL);
    atomic_init(&eng->player_wake_pending, false);
    atomic_init(&eng->shutting_down, false);

    eng->http = sb_http_new();
    if (!eng->http) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to create HTTP client");
        sb_engine_free(eng);
        return NULL;
    }

    eng->art = sb_art_start(paths->art_cache_dir, tuning->art_cache_max_bytes,
                            tuning->art_fetch_concurrency, eng->http, loop, err);
    if (!eng->art) {
        sb_engine_free(eng);
        return NULL;
    }

    char session_path[SB_PATH_MAX];
    snprintf(session_path, sizeof(session_path), "%.1000s/session.json", paths->data_dir);
    eng->auth = sb_auth_load(session_path);
    if (!eng->auth) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to load auth store");
        sb_engine_free(eng);
        return NULL;
    }

    sb_innertube_init(&eng->innertube, eng->http, eng->auth);

    eng->ejs = sb_ejs_new(paths->cache_dir);
    if (!eng->ejs) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to init EJS solver");
        sb_engine_free(eng);
        return NULL;
    }

    eng->streams = sb_stream_resolver_new(&eng->innertube, eng->ejs);
    if (!eng->streams) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to init stream resolver");
        sb_engine_free(eng);
        return NULL;
    }

    eng->offline = sb_offline_new(paths->offline_cache_dir, tuning->offline_cache_max_bytes,
                                  tuning->offline_download_concurrency, eng->http, eng->streams,
                                  eng->art, on_offline_emit, eng);
    if (!eng->offline) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to init offline store");
        sb_engine_free(eng);
        return NULL;
    }

    sb_loop_set_wakeup(loop, on_loop_wakeup, eng);
    eng->sweep_timer_id = sb_loop_add_timer(loop, SB_HTTP_SWEEP_INTERVAL_MS,
                                            SB_HTTP_SWEEP_INTERVAL_MS, on_sweep_timer, eng);
    eng->rotate_timer_id = sb_loop_add_timer(loop, SB_COOKIE_ROTATE_INTERVAL_MS,
                                             SB_COOKIE_ROTATE_INTERVAL_MS, on_rotate_timer, eng);
    return eng;
}

void sb_engine_attach_server(sb_engine_t *eng, sb_server_t *srv) {
    if (eng) eng->srv = srv;
}

void sb_engine_set_innertube_origin(sb_engine_t *eng, const char *origin) {
    if (!eng || !origin) return;
    sb_innertube_set_origin(&eng->innertube, origin);
    if (eng->streams) sb_stream_resolver_set_fallback_origin(eng->streams, origin);
}

void sb_engine_set_mpris_enabled(sb_engine_t *eng, bool enabled) {
    if (eng) eng->mpris_enabled = enabled;
}

void sb_engine_free(sb_engine_t *eng) {
    if (!eng) return;

    atomic_store_explicit(&eng->shutting_down, true, memory_order_release);

    if (eng->loop) {
        if (eng->viz_timer_id) sb_loop_del_timer(eng->loop, eng->viz_timer_id);
        if (eng->sweep_timer_id) sb_loop_del_timer(eng->loop, eng->sweep_timer_id);
        if (eng->rotate_timer_id) sb_loop_del_timer(eng->loop, eng->rotate_timer_id);
        sb_loop_set_wakeup(eng->loop, NULL, NULL);
    }

    sb_engine_stop_sync(eng);

    if (eng->mpris) {
        sb_mpris_free(eng->mpris);
        eng->mpris = NULL;
    }

    /* Wait for all background workers to finish before freeing subsystems. */
    pthread_mutex_lock(&eng->worker_mu);
    while (eng->active_workers > 0) {
        pthread_cond_wait(&eng->worker_cv, &eng->worker_mu);
    }
    pthread_mutex_unlock(&eng->worker_mu);

    /* Free remaining queued post nodes. */
    pthread_mutex_lock(&eng->post_mu);
    post_node_t *n = eng->post_head;
    eng->post_head = eng->post_tail = NULL;
    pthread_mutex_unlock(&eng->post_mu);
    while (n) {
        post_node_t *next = n->next;
        post_node_free(n);
        n = next;
    }

    if (eng->offline) sb_offline_free(eng->offline);
    if (eng->streams) sb_stream_resolver_free(eng->streams);
    if (eng->ejs) sb_ejs_free(eng->ejs);
    if (eng->art) sb_art_free(eng->art);
    if (eng->auth) sb_auth_free(eng->auth);
    if (eng->http) sb_http_free(eng->http);

    for (size_t i = 0; i < eng->channel_count; i++) sb_channel_free(&eng->channels[i]);
    free(eng->channels);
    sb_queue_free(&eng->queue);
    like_map_free(&eng->pb.like_cache);

    pthread_cond_destroy(&eng->worker_cv);
    pthread_mutex_destroy(&eng->worker_mu);
    pthread_mutex_destroy(&eng->post_mu);
    pthread_mutex_destroy(&eng->mu);
    free(eng);
}

static void worker_initial_start(sb_engine_t *eng, void *arg) {
    (void)arg;
    sb_err_t err;
    sb_err_clear(&err);
    if (!engine_start(eng, NULL, &err)) {
        SB_WARN("engine", "initial native engine start failed: %s", err.message);
    }
}

int sb_run_daemon(const sb_paths_t *paths, const sb_tuning_t *tuning) {
    sb_loop_t *loop = sb_loop_new(true);
    if (!loop) {
        SB_ERR("daemon", "failed to create epoll loop");
        return 1;
    }

    sb_err_t err;
    sb_err_clear(&err);
    sb_engine_t *eng = sb_engine_new(loop, paths, tuning, &err);
    if (!eng) {
        SB_ERR("daemon", "engine init: %s: %s", sb_err_code_str(err.code), err.message);
        sb_loop_free(loop);
        return 1;
    }

    sb_server_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.on_rpc_async = sb_engine_on_rpc;
    opts.on_viz_change = sb_engine_on_viz_change;
    opts.ud = eng;

    sb_server_t *srv = sb_server_start(loop, paths, &opts, &err);
    if (!srv) {
        SB_ERR("daemon", "%s: %s", sb_err_code_str(err.code), err.message);
        sb_engine_free(eng);
        sb_loop_free(loop);
        return 1;
    }
    sb_engine_attach_server(eng, srv);
    (void)spawn_worker(eng, worker_initial_start, NULL);

    sb_trim_heap();
    int rc = sb_loop_run(loop);

    sb_engine_stop_sync(eng);
    sb_server_free(srv);
    sb_engine_free(eng);
    sb_loop_free(loop);
    return rc == 0 ? 0 : 1;
}
