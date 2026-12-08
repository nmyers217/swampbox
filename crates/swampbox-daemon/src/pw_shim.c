#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef void (*SwampboxFillCb)(void *userdata, float *out, uint32_t frames);

typedef struct SwampboxPw {
    struct pw_thread_loop *loop;
    struct pw_stream *stream;
    uint32_t sample_rate;
    uint32_t channels;
    SwampboxFillCb fill_cb;
    void *userdata;
} SwampboxPw;

static pthread_once_t g_pw_init_once = PTHREAD_ONCE_INIT;

static void init_pipewire_once(void) {
    pw_init(NULL, NULL);
}

static void on_process(void *userdata) {
    SwampboxPw *pw = (SwampboxPw *)userdata;
    struct pw_buffer *b = pw_stream_dequeue_buffer(pw->stream);
    if (b == NULL) {
        return;
    }

    struct spa_buffer *buf = b->buffer;
    float *dst = (float *)buf->datas[0].data;
    if (dst == NULL) {
        pw_stream_queue_buffer(pw->stream, b);
        return;
    }

    uint32_t stride = sizeof(float) * pw->channels;
    uint32_t n_frames = buf->datas[0].maxsize / stride;
    if (b->requested > 0 && b->requested < n_frames) {
        n_frames = (uint32_t)b->requested;
    }

    if (n_frames > 0) {
        pw->fill_cb(pw->userdata, dst, n_frames);
    }

    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = (int32_t)stride;
    buf->datas[0].chunk->size = n_frames * stride;

    pw_stream_queue_buffer(pw->stream, b);
}

static const struct pw_stream_events g_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .process = on_process,
};

SwampboxPw *swampbox_pw_open(
    uint32_t sample_rate,
    uint32_t channels,
    SwampboxFillCb fill_cb,
    void *userdata
) {
    if (sample_rate == 0 || channels == 0 || fill_cb == NULL) {
        return NULL;
    }

    pthread_once(&g_pw_init_once, init_pipewire_once);

    SwampboxPw *pw = (SwampboxPw *)calloc(1, sizeof(SwampboxPw));
    if (pw == NULL) {
        return NULL;
    }
    pw->sample_rate = sample_rate;
    pw->channels = channels;
    pw->fill_cb = fill_cb;
    pw->userdata = userdata;

    pw->loop = pw_thread_loop_new("swampbox-pw", NULL);
    if (pw->loop == NULL) {
        free(pw);
        return NULL;
    }

    pw_thread_loop_lock(pw->loop);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_APP_NAME, "Swampbox",
        PW_KEY_NODE_NAME, "Swampbox",
        PW_KEY_NODE_DESCRIPTION, "Swampbox",
        NULL
    );

    pw->stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(pw->loop),
        "Swampbox",
        props,
        &g_stream_events,
        pw
    );
    if (pw->stream == NULL) {
        pw_thread_loop_unlock(pw->loop);
        pw_thread_loop_destroy(pw->loop);
        free(pw);
        return NULL;
    }

    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    struct spa_audio_info_raw info;
    memset(&info, 0, sizeof(info));
    info.format = SPA_AUDIO_FORMAT_F32;
    info.rate = sample_rate;
    info.channels = channels;
    if (channels == 2) {
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
    } else if (channels == 1) {
        info.position[0] = SPA_AUDIO_CHANNEL_MONO;
    }

    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

    int rc = pw_stream_connect(
        pw->stream,
        PW_DIRECTION_OUTPUT,
        PW_ID_ANY,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
        params,
        1
    );
    if (rc < 0) {
        pw_stream_destroy(pw->stream);
        pw_thread_loop_unlock(pw->loop);
        pw_thread_loop_destroy(pw->loop);
        free(pw);
        return NULL;
    }

    pw_thread_loop_unlock(pw->loop);

    if (pw_thread_loop_start(pw->loop) < 0) {
        pw_thread_loop_lock(pw->loop);
        pw_stream_destroy(pw->stream);
        pw_thread_loop_unlock(pw->loop);
        pw_thread_loop_destroy(pw->loop);
        free(pw);
        return NULL;
    }

    return pw;
}

void swampbox_pw_set_active(SwampboxPw *pw, int active) {
    if (pw == NULL || pw->loop == NULL || pw->stream == NULL) {
        return;
    }
    pw_thread_loop_lock(pw->loop);
    pw_stream_set_active(pw->stream, active != 0);
    pw_thread_loop_unlock(pw->loop);
}

void swampbox_pw_close(SwampboxPw *pw) {
    if (pw == NULL) {
        return;
    }
    if (pw->loop != NULL) {
        pw_thread_loop_stop(pw->loop);
        if (pw->stream != NULL) {
            pw_stream_destroy(pw->stream);
        }
        pw_thread_loop_destroy(pw->loop);
    }
    free(pw);
}
