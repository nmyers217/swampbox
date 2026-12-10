#include "audio/pw.h"

#include "core/log.h"

#include <dlfcn.h>
#include <pipewire/pipewire.h>
#include <pthread.h>
#include <spa/param/audio/format-utils.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- Lazy dlopen("libpipewire-0.3.so.0") ---------- */

typedef void (*fn_pw_init_t)(int *argc, char **argv[]);
typedef struct pw_thread_loop *(*fn_pw_tl_new_t)(const char *name, const struct spa_dict *props);
typedef void (*fn_pw_tl_lock_t)(struct pw_thread_loop *loop);
typedef void (*fn_pw_tl_unlock_t)(struct pw_thread_loop *loop);
typedef struct pw_loop *(*fn_pw_tl_get_loop_t)(struct pw_thread_loop *loop);
typedef int  (*fn_pw_tl_start_t)(struct pw_thread_loop *loop);
typedef void (*fn_pw_tl_stop_t)(struct pw_thread_loop *loop);
typedef void (*fn_pw_tl_destroy_t)(struct pw_thread_loop *loop);
typedef struct pw_properties *(*fn_pw_props_new_t)(const char *key, ...);
typedef struct pw_stream *(*fn_pw_stream_new_simple_t)(struct pw_loop *loop, const char *name,
                                                       struct pw_properties *props,
                                                       const struct pw_stream_events *events,
                                                       void *data);
typedef int  (*fn_pw_stream_connect_t)(struct pw_stream *stream, enum pw_direction direction,
                                       uint32_t target_id, enum pw_stream_flags flags,
                                       const struct spa_pod **params, uint32_t n_params);
typedef int  (*fn_pw_stream_set_active_t)(struct pw_stream *stream, bool active);
typedef struct pw_buffer *(*fn_pw_stream_deq_t)(struct pw_stream *stream);
typedef int  (*fn_pw_stream_q_t)(struct pw_stream *stream, struct pw_buffer *buffer);
typedef void (*fn_pw_stream_destroy_t)(struct pw_stream *stream);

typedef struct {
    bool loaded;
    bool ok;
    fn_pw_init_t init;
    fn_pw_tl_new_t tl_new;
    fn_pw_tl_lock_t tl_lock;
    fn_pw_tl_unlock_t tl_unlock;
    fn_pw_tl_get_loop_t tl_get_loop;
    fn_pw_tl_start_t tl_start;
    fn_pw_tl_stop_t tl_stop;
    fn_pw_tl_destroy_t tl_destroy;
    fn_pw_props_new_t props_new;
    fn_pw_stream_new_simple_t stream_new_simple;
    fn_pw_stream_connect_t stream_connect;
    fn_pw_stream_set_active_t stream_set_active;
    fn_pw_stream_deq_t stream_deq;
    fn_pw_stream_q_t stream_q;
    fn_pw_stream_destroy_t stream_destroy;
    char err[128];
} pw_api_t;

static pthread_mutex_t g_pw_mu = PTHREAD_MUTEX_INITIALIZER;
static pw_api_t g_pw;

#define LOAD_PW_SYM(handle, field, sym_name)                                     \
    do {                                                                         \
        void *_p = dlsym((handle), (sym_name));                                  \
        if (!_p) {                                                               \
            snprintf(g_pw.err, sizeof(g_pw.err), "missing symbol %s", sym_name); \
            goto fail;                                                           \
        }                                                                        \
        memcpy(&g_pw.field, &_p, sizeof(_p));                                    \
    } while (0)

static bool load_pw_api(sb_err_t *err) {
    pthread_mutex_lock(&g_pw_mu);
    if (!g_pw.loaded) {
        g_pw.loaded = true;
        void *h = dlopen("libpipewire-0.3.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!h) h = dlopen("libpipewire-0.3.so", RTLD_LAZY | RTLD_LOCAL);
        if (!h) {
            snprintf(g_pw.err, sizeof(g_pw.err), "libpipewire-0.3.so.0 not found");
            goto fail;
        }
        LOAD_PW_SYM(h, init, "pw_init");
        LOAD_PW_SYM(h, tl_new, "pw_thread_loop_new");
        LOAD_PW_SYM(h, tl_lock, "pw_thread_loop_lock");
        LOAD_PW_SYM(h, tl_unlock, "pw_thread_loop_unlock");
        LOAD_PW_SYM(h, tl_get_loop, "pw_thread_loop_get_loop");
        LOAD_PW_SYM(h, tl_start, "pw_thread_loop_start");
        LOAD_PW_SYM(h, tl_stop, "pw_thread_loop_stop");
        LOAD_PW_SYM(h, tl_destroy, "pw_thread_loop_destroy");
        LOAD_PW_SYM(h, props_new, "pw_properties_new");
        LOAD_PW_SYM(h, stream_new_simple, "pw_stream_new_simple");
        LOAD_PW_SYM(h, stream_connect, "pw_stream_connect");
        LOAD_PW_SYM(h, stream_set_active, "pw_stream_set_active");
        LOAD_PW_SYM(h, stream_deq, "pw_stream_dequeue_buffer");
        LOAD_PW_SYM(h, stream_q, "pw_stream_queue_buffer");
        LOAD_PW_SYM(h, stream_destroy, "pw_stream_destroy");

        g_pw.init(NULL, NULL);
        g_pw.ok = true;
    }
fail:
    ;
    bool ok = g_pw.ok;
    if (!ok) sb_err_set(err, SB_ERR_AUDIO_FAILED, "%s", g_pw.err);
    pthread_mutex_unlock(&g_pw_mu);
    return ok;
}

struct sb_pw_out {
    struct pw_thread_loop *loop;
    struct pw_stream *stream;
    uint32_t sample_rate;
    sb_ring_t ring;

    pthread_mutex_t dsp_mu;
    sb_dsp_params_t dsp_params;
    _Atomic uint64_t dsp_version;
    _Atomic uint64_t played_frames;
    atomic_bool paused;
    sb_rt_dsp_t rt_dsp;
    sb_viz_tap_t *viz_tap;
};

static void on_pw_process(void *userdata) {
    sb_pw_out_t *pw = (sb_pw_out_t *)userdata;
    struct pw_buffer *b = g_pw.stream_deq(pw->stream);
    if (!b) return;

    struct spa_buffer *buf = b->buffer;
    float *dst = (float *)buf->datas[0].data;
    if (!dst) {
        g_pw.stream_q(pw->stream, b);
        return;
    }

    uint32_t stride = sizeof(float) * 2U;
    uint32_t n_frames = buf->datas[0].maxsize / stride;
    if (b->requested > 0 && b->requested < n_frames) {
        n_frames = (uint32_t)b->requested;
    }

    size_t sample_count = (size_t)n_frames * 2U;
    if (n_frames > 0) {
        if (atomic_load_explicit(&pw->paused, memory_order_acquire)) {
            memset(dst, 0, sample_count * sizeof(float));
        } else {
            size_t popped = sb_ring_pop(&pw->ring, dst, sample_count);
            if (popped < sample_count) {
                memset(dst + popped, 0, (sample_count - popped) * sizeof(float));
            }
            uint64_t ver = atomic_load_explicit(&pw->dsp_version, memory_order_acquire);
            if (ver != pw->rt_dsp.seen_version && pthread_mutex_trylock(&pw->dsp_mu) == 0) {
                pw->rt_dsp.params = pw->dsp_params;
                pw->rt_dsp.seen_version = ver;
                pthread_mutex_unlock(&pw->dsp_mu);
            }
            if (popped > 0) {
                sb_rt_dsp_process_interleaved(&pw->rt_dsp, dst, popped);
                if (pw->viz_tap) {
                    sb_viz_tap_push_stereo(pw->viz_tap, dst, popped, pw->rt_dsp.cur_gain);
                }
                atomic_fetch_add_explicit(&pw->played_frames, (uint64_t)(popped / 2),
                                          memory_order_relaxed);
            }
        }
    }

    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = (int32_t)stride;
    buf->datas[0].chunk->size = n_frames * stride;
    g_pw.stream_q(pw->stream, b);
}

static const struct pw_stream_events g_pw_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .process = on_pw_process,
};

sb_pw_out_t *sb_pw_open(uint32_t sample_rate, const sb_dsp_params_t *initial_dsp,
                        bool paused, sb_viz_tap_t *viz_tap, sb_err_t *err) {
    if (sample_rate == 0 || !initial_dsp) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "invalid pw_open args");
        return NULL;
    }
    if (!load_pw_api(err)) return NULL;

    sb_pw_out_t *pw = calloc(1, sizeof(*pw));
    if (!pw) return NULL;
    pw->sample_rate = sample_rate;
    if (!sb_ring_init(&pw->ring, 32768)) {
        free(pw);
        return NULL;
    }
    pthread_mutex_init(&pw->dsp_mu, NULL);
    pw->dsp_params = *initial_dsp;
    atomic_init(&pw->dsp_version, 1);
    atomic_init(&pw->played_frames, 0);
    atomic_init(&pw->paused, paused);
    sb_rt_dsp_init(&pw->rt_dsp, initial_dsp, 1);
    pw->viz_tap = viz_tap;
    if (viz_tap) sb_viz_tap_set_sample_rate(viz_tap, sample_rate);

    pw->loop = g_pw.tl_new("swampbox-pw", NULL);
    if (!pw->loop) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pw_thread_loop_new failed");
        sb_pw_close(pw);
        return NULL;
    }

    g_pw.tl_lock(pw->loop);

    struct pw_properties *props = g_pw.props_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_APP_NAME, "Swampbox",
        PW_KEY_NODE_NAME, "Swampbox",
        PW_KEY_NODE_DESCRIPTION, "Swampbox",
        NULL);

    pw->stream = g_pw.stream_new_simple(
        g_pw.tl_get_loop(pw->loop), "Swampbox", props, &g_pw_stream_events, pw);
    if (!pw->stream) {
        g_pw.tl_unlock(pw->loop);
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pw_stream_new_simple failed");
        sb_pw_close(pw);
        return NULL;
    }

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_audio_info_raw info;
    memset(&info, 0, sizeof(info));
    info.format = SPA_AUDIO_FORMAT_F32;
    info.rate = sample_rate;
    info.channels = 2;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;

    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

    int rc = g_pw.stream_connect(
        pw->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
        params, 1);
    if (rc < 0) {
        g_pw.stream_destroy(pw->stream);
        pw->stream = NULL;
        g_pw.tl_unlock(pw->loop);
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pw_stream_connect failed: %d", rc);
        sb_pw_close(pw);
        return NULL;
    }

    if (paused) {
        g_pw.stream_set_active(pw->stream, false);
    }
    g_pw.tl_unlock(pw->loop);

    if (g_pw.tl_start(pw->loop) < 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pw_thread_loop_start failed");
        sb_pw_close(pw);
        return NULL;
    }

    SB_INFO("audio", "PipeWire playback stream opened (%u Hz, stereo f32)", sample_rate);
    return pw;
}

void sb_pw_close(sb_pw_out_t *pw) {
    if (!pw) return;
    if (pw->loop && g_pw.ok) {
        g_pw.tl_stop(pw->loop);
        if (pw->stream) {
            g_pw.stream_destroy(pw->stream);
            pw->stream = NULL;
        }
        g_pw.tl_destroy(pw->loop);
        pw->loop = NULL;
    }
    pthread_mutex_destroy(&pw->dsp_mu);
    sb_ring_free(&pw->ring);
    free(pw);
}

void sb_pw_set_active(sb_pw_out_t *pw, bool active) {
    if (!pw || !pw->loop || !pw->stream) return;
    atomic_store_explicit(&pw->paused, !active, memory_order_release);
    g_pw.tl_lock(pw->loop);
    g_pw.stream_set_active(pw->stream, active);
    g_pw.tl_unlock(pw->loop);
}

void sb_pw_update_dsp(sb_pw_out_t *pw, const sb_dsp_params_t *params) {
    if (!pw || !params) return;
    pthread_mutex_lock(&pw->dsp_mu);
    pw->dsp_params = *params;
    atomic_fetch_add_explicit(&pw->dsp_version, 1, memory_order_release);
    pthread_mutex_unlock(&pw->dsp_mu);
}

void sb_pw_clear_ring(sb_pw_out_t *pw) {
    if (!pw) return;
    sb_pw_set_active(pw, false);
    sb_ring_clear(&pw->ring);
}

uint32_t sb_pw_sample_rate(const sb_pw_out_t *pw) { return pw ? pw->sample_rate : 0; }
sb_ring_t *sb_pw_ring(sb_pw_out_t *pw) { return pw ? &pw->ring : NULL; }
uint64_t sb_pw_played_frames(const sb_pw_out_t *pw) {
    return pw ? atomic_load_explicit(&pw->played_frames, memory_order_relaxed) : 0;
}
void sb_pw_set_played_frames(sb_pw_out_t *pw, uint64_t frames) {
    if (pw) atomic_store_explicit(&pw->played_frames, frames, memory_order_relaxed);
}
