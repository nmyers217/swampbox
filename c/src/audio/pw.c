#include "audio/pw.h"

#include "core/log.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* Direct PulseAudio native protocol v16 over $XDG_RUNTIME_DIR/pulse/native
 * (served natively by pipewire-pulse with zero libpipewire/libspa/libdbus/libsystemd). */

#define PA_CMD_ERROR                  0
#define PA_CMD_REPLY                  2
#define PA_CMD_CREATE_PLAYBACK_STREAM 3
#define PA_CMD_DELETE_PLAYBACK_STREAM 4
#define PA_CMD_AUTH                   8
#define PA_CMD_SET_CLIENT_NAME        9
#define PA_CMD_CORK_PLAYBACK_STREAM   22
#define PA_CMD_FLUSH_PLAYBACK_STREAM  25
#define PA_CMD_REQUEST                61

#define PA_TAG_STRING        't'
#define PA_TAG_STRING_NULL   'N'
#define PA_TAG_U32           'L'
#define PA_TAG_SAMPLE_SPEC   'a'
#define PA_TAG_ARBITRARY     'x'
#define PA_TAG_BOOL_TRUE     '1'
#define PA_TAG_BOOL_FALSE    '0'
#define PA_TAG_CHANNEL_MAP   'm'
#define PA_TAG_CVOLUME       'v'
#define PA_TAG_PROPLIST      'P'

#define PA_SAMPLE_FLOAT32LE  5
#define PA_CH_FRONT_LEFT     1
#define PA_CH_FRONT_RIGHT    2
#define PA_VOLUME_NORM       0x10000U

typedef struct {
    uint8_t buf[2048];
    size_t len;
    bool overflow;
} tbuf_t;

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void tb_u8(tbuf_t *t, uint8_t v) {
    if (t->len + 1 > sizeof(t->buf)) { t->overflow = true; return; }
    t->buf[t->len++] = v;
}
static void tb_be32(tbuf_t *t, uint32_t v) {
    if (t->len + 4 > sizeof(t->buf)) { t->overflow = true; return; }
    put_be32(t->buf + t->len, v);
    t->len += 4;
}
static void tb_tag_u32(tbuf_t *t, uint32_t v) { tb_u8(t, PA_TAG_U32); tb_be32(t, v); }
static void tb_tag_bool(tbuf_t *t, int v) { tb_u8(t, v ? PA_TAG_BOOL_TRUE : PA_TAG_BOOL_FALSE); }
static void tb_tag_str(tbuf_t *t, const char *s) {
    if (!s) { tb_u8(t, PA_TAG_STRING_NULL); return; }
    size_t n = strlen(s) + 1;
    if (t->len + 1 + n > sizeof(t->buf)) { t->overflow = true; return; }
    tb_u8(t, PA_TAG_STRING);
    memcpy(t->buf + t->len, s, n);
    t->len += n;
}
static void tb_tag_arb(tbuf_t *t, const void *d, uint32_t n) {
    if (t->len + 5 + (size_t)n > sizeof(t->buf)) { t->overflow = true; return; }
    tb_u8(t, PA_TAG_ARBITRARY);
    tb_be32(t, n);
    if (n) { memcpy(t->buf + t->len, d, n); t->len += n; }
}
static void tb_proplist_begin(tbuf_t *t) { tb_u8(t, PA_TAG_PROPLIST); }
static void tb_proplist_kv(tbuf_t *t, const char *k, const char *v) {
    uint32_t vlen = (uint32_t)(strlen(v) + 1);
    tb_tag_str(t, k);
    tb_tag_u32(t, vlen);
    tb_tag_arb(t, v, vlen);
}
static void tb_proplist_end(tbuf_t *t) { tb_u8(t, PA_TAG_STRING_NULL); }

static int write_all_sock(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n > 0) { p += n; len -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static int read_exact_sock(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n > 0) { p += n; len -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}

static int send_pkt(int fd, uint32_t channel, const void *payload, uint32_t len) {
    uint8_t hdr[20];
    put_be32(hdr + 0, len);
    put_be32(hdr + 4, channel);
    put_be32(hdr + 8, 0);
    put_be32(hdr + 12, 0);
    put_be32(hdr + 16, 0);
    if (write_all_sock(fd, hdr, 20) != 0) return -1;
    if (len > 0 && write_all_sock(fd, payload, len) != 0) return -1;
    return 0;
}

static int recv_pkt(int fd, uint32_t *out_chan, uint8_t *payload, size_t cap, uint32_t *out_len) {
    uint8_t hdr[20];
    if (read_exact_sock(fd, hdr, 20) != 0) return -1;
    uint32_t len = get_be32(hdr + 0);
    *out_chan = get_be32(hdr + 4);
    *out_len = len;
    if (len > cap) {
        uint8_t trash[512];
        uint32_t rem = len;
        while (rem > 0) {
            uint32_t chunk = rem > sizeof(trash) ? (uint32_t)sizeof(trash) : rem;
            if (read_exact_sock(fd, trash, chunk) != 0) return -1;
            rem -= chunk;
        }
        *out_len = 0;
        return 0;
    }
    if (len > 0 && read_exact_sock(fd, payload, len) != 0) return -1;
    return 0;
}

static int parse_u32(const uint8_t *p, size_t len, size_t *pos, uint32_t *out) {
    if (*pos + 5 > len || p[*pos] != PA_TAG_U32) return -1;
    *out = get_be32(p + *pos + 1);
    *pos += 5;
    return 0;
}

static void read_pulse_cookie(uint8_t cookie[256]) {
    memset(cookie, 0, 256);
    const char *home = getenv("HOME");
    if (!home) return;
    char path[512];
    snprintf(path, sizeof(path), "%s/.config/pulse/cookie", home);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t n = read(fd, cookie, 256);
    (void)n;
    close(fd);
}

static bool resolve_pulse_socket(char *out, size_t out_cap) {
    const char *ps = getenv("PULSE_SERVER");
    if (ps && strncmp(ps, "unix:", 5) == 0 && ps[5]) {
        return (size_t)snprintf(out, out_cap, "%s", ps + 5) < out_cap;
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        if ((size_t)snprintf(out, out_cap, "%s/pulse/native", xdg) < out_cap && access(out, F_OK) == 0) {
            return true;
        }
    }
    return (size_t)snprintf(out, out_cap, "/run/user/%u/pulse/native", (unsigned)getuid()) < out_cap;
}

struct sb_pw_out {
    int sock_fd;
    int wake_fd;
    uint32_t stream_chan;
    uint32_t initial_credit;
    uint32_t sample_rate;
    uint32_t next_tag;
    sb_ring_t ring;

    pthread_mutex_t dsp_mu;
    sb_dsp_params_t dsp_params;
    _Atomic uint64_t dsp_version;
    _Atomic uint64_t played_frames;
    atomic_bool paused;
    atomic_bool want_flush;
    atomic_bool stop_flag;
    atomic_bool broken;
    sb_rt_dsp_t rt_dsp;
    sb_viz_tap_t *viz_tap;

    pthread_t io_thread;
    bool thread_started;
};

static void wake_io(sb_pw_out_t *pw) {
    if (pw->wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t n = write(pw->wake_fd, &one, sizeof(one));
        (void)n;
    }
}

static void *pulse_io_thread(void *arg) {
    sb_pw_out_t *pw = (sb_pw_out_t *)arg;
    uint32_t credit = pw->initial_credit;
    bool sent_cork = atomic_load_explicit(&pw->paused, memory_order_acquire);
    uint8_t rbuf[2048];
    float chunk[1024 * 2];

    while (!atomic_load_explicit(&pw->stop_flag, memory_order_acquire)) {
        bool want_cork = atomic_load_explicit(&pw->paused, memory_order_acquire);
        if (want_cork != sent_cork) {
            tbuf_t t = { .len = 0 };
            tb_tag_u32(&t, PA_CMD_CORK_PLAYBACK_STREAM);
            tb_tag_u32(&t, pw->next_tag++);
            tb_tag_u32(&t, pw->stream_chan);
            tb_tag_bool(&t, want_cork ? 1 : 0);
            if (send_pkt(pw->sock_fd, 0xFFFFFFFFU, t.buf, (uint32_t)t.len) != 0) break;
            sent_cork = want_cork;
        }

        if (atomic_exchange_explicit(&pw->want_flush, false, memory_order_acq_rel)) {
            tbuf_t t = { .len = 0 };
            tb_tag_u32(&t, PA_CMD_FLUSH_PLAYBACK_STREAM);
            tb_tag_u32(&t, pw->next_tag++);
            tb_tag_u32(&t, pw->stream_chan);
            if (send_pkt(pw->sock_fd, 0xFFFFFFFFU, t.buf, (uint32_t)t.len) != 0) break;
        }

        while (!want_cork && credit >= 256) {
            size_t max_frames = credit / (sizeof(float) * 2U);
            if (max_frames > 1024) max_frames = 1024;
            size_t avail_frames = sb_ring_avail_read(&pw->ring) / 2U;
            if (avail_frames == 0) break;
            size_t n_frames = avail_frames < max_frames ? avail_frames : max_frames;
            size_t sample_count = n_frames * 2U;
            size_t popped = sb_ring_pop(&pw->ring, chunk, sample_count);
            if (popped == 0) break;

            uint64_t ver = atomic_load_explicit(&pw->dsp_version, memory_order_acquire);
            if (ver != pw->rt_dsp.seen_version && pthread_mutex_trylock(&pw->dsp_mu) == 0) {
                pw->rt_dsp.params = pw->dsp_params;
                pw->rt_dsp.seen_version = ver;
                pthread_mutex_unlock(&pw->dsp_mu);
            }

            sb_rt_dsp_process_interleaved(&pw->rt_dsp, chunk, popped);
            if (pw->viz_tap) {
                sb_viz_tap_push_stereo(pw->viz_tap, chunk, popped, pw->rt_dsp.cur_gain);
            }
            uint32_t bytes = (uint32_t)(popped * sizeof(float));
            if (send_pkt(pw->sock_fd, pw->stream_chan, chunk, bytes) != 0) {
                goto done;
            }
            credit -= bytes;
            atomic_fetch_add_explicit(&pw->played_frames, (uint64_t)(popped / 2U), memory_order_release);
        }

        struct pollfd pfds[2] = {
            { .fd = pw->sock_fd, .events = POLLIN, .revents = 0 },
            { .fd = pw->wake_fd, .events = POLLIN, .revents = 0 },
        };
        int timeout_ms = (!want_cork && credit >= 256) ? 5 : 40;
        int rc = poll(pfds, 2, timeout_ms);
        if (rc < 0 && errno != EINTR) break;

        if (rc > 0 && (pfds[1].revents & POLLIN)) {
            uint64_t v = 0;
            ssize_t n = read(pw->wake_fd, &v, sizeof(v));
            (void)n;
        }
        if (rc > 0 && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (pfds[0].revents & (POLLHUP | POLLERR)) break;
            /* Drain all queued server replies/requests so PA_CMD_REQUEST never backs up behind PA_CMD_REPLY */
            for (;;) {
                uint32_t rchan = 0, rlen = 0;
                if (recv_pkt(pw->sock_fd, &rchan, rbuf, sizeof(rbuf), &rlen) != 0) goto done;
                if (rchan == 0xFFFFFFFFU && rlen >= 20) {
                    size_t pos = 0;
                    uint32_t c2 = 0, t2 = 0, ch2 = 0, add = 0;
                    if (parse_u32(rbuf, rlen, &pos, &c2) == 0 && c2 == PA_CMD_REQUEST &&
                        parse_u32(rbuf, rlen, &pos, &t2) == 0 &&
                        parse_u32(rbuf, rlen, &pos, &ch2) == 0 &&
                        parse_u32(rbuf, rlen, &pos, &add) == 0) {
                        uint64_t next_credit = (uint64_t)credit + (uint64_t)add;
                        credit = (next_credit > 131072ULL) ? 131072U : (uint32_t)next_credit;
                    }
                }
                struct pollfd more = { .fd = pw->sock_fd, .events = POLLIN, .revents = 0 };
                int mrc = poll(&more, 1, 0);
                if (mrc <= 0) break;
                if (more.revents & (POLLHUP | POLLERR)) goto done;
                if (!(more.revents & POLLIN)) break;
            }
        }
    }

done:
    if (!atomic_load_explicit(&pw->stop_flag, memory_order_acquire)) {
        SB_WARN("audio", "pipewire-pulse socket disconnected; marking stream for reconnect");
        atomic_store_explicit(&pw->broken, true, memory_order_release);
    }
    return NULL;
}

sb_pw_out_t *sb_pw_open(uint32_t sample_rate, const sb_dsp_params_t *initial_dsp,
                        bool paused, sb_viz_tap_t *viz_tap, sb_err_t *err) {
    char spath[256];
    if (!resolve_pulse_socket(spath, sizeof(spath))) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse socket path too long");
        return NULL;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse socket: %s", strerror(errno));
        return NULL;
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    size_t slen = strlen(spath);
    if (slen >= sizeof(sa.sun_path)) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse socket path exceeds sun_path");
        close(fd);
        return NULL;
    }
    memcpy(sa.sun_path, spath, slen + 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "connect %s: %s", spath, strerror(errno));
        close(fd);
        return NULL;
    }

    uint8_t cookie[256];
    read_pulse_cookie(cookie);
    uint8_t rbuf[2048];
    uint32_t rchan = 0, rlen = 0, cmd = 0, tag = 0;

    /* 1. AUTH (v16, no SHM) */
    tbuf_t t = { .len = 0 };
    tb_tag_u32(&t, PA_CMD_AUTH);
    tb_tag_u32(&t, 1);
    tb_tag_u32(&t, 16);
    tb_tag_arb(&t, cookie, 256);
    if (send_pkt(fd, 0xFFFFFFFFU, t.buf, (uint32_t)t.len) != 0 ||
        recv_pkt(fd, &rchan, rbuf, sizeof(rbuf), &rlen) != 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse AUTH I/O failed");
        close(fd);
        return NULL;
    }
    size_t pos = 0;
    uint32_t srv_ver = 0;
    if (parse_u32(rbuf, rlen, &pos, &cmd) != 0 || cmd != PA_CMD_REPLY ||
        parse_u32(rbuf, rlen, &pos, &tag) != 0 ||
        parse_u32(rbuf, rlen, &pos, &srv_ver) != 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse AUTH rejected");
        close(fd);
        return NULL;
    }

    /* 2. SET_CLIENT_NAME */
    char pid_str[32];
    snprintf(pid_str, sizeof(pid_str), "%lu", (unsigned long)getpid());
    t.len = 0;
    tb_tag_u32(&t, PA_CMD_SET_CLIENT_NAME);
    tb_tag_u32(&t, 2);
    tb_proplist_begin(&t);
    tb_proplist_kv(&t, "application.name", "Swampbox");
    tb_proplist_kv(&t, "application.process.id", pid_str);
    tb_proplist_kv(&t, "application.process.binary", "swampbox");
    tb_proplist_kv(&t, "media.role", "music");
    tb_proplist_end(&t);
    if (send_pkt(fd, 0xFFFFFFFFU, t.buf, (uint32_t)t.len) != 0 ||
        recv_pkt(fd, &rchan, rbuf, sizeof(rbuf), &rlen) != 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse SET_CLIENT_NAME failed");
        close(fd);
        return NULL;
    }

    /* 3. CREATE_PLAYBACK_STREAM */
    t.len = 0;
    tb_tag_u32(&t, PA_CMD_CREATE_PLAYBACK_STREAM);
    tb_tag_u32(&t, 3);
    tb_u8(&t, PA_TAG_SAMPLE_SPEC);
    tb_u8(&t, PA_SAMPLE_FLOAT32LE);
    tb_u8(&t, 2);
    tb_be32(&t, sample_rate);
    tb_u8(&t, PA_TAG_CHANNEL_MAP);
    tb_u8(&t, 2);
    tb_u8(&t, PA_CH_FRONT_LEFT);
    tb_u8(&t, PA_CH_FRONT_RIGHT);
    tb_tag_u32(&t, 0xFFFFFFFFU);
    tb_tag_str(&t, NULL);
    tb_tag_u32(&t, 131072);
    tb_tag_bool(&t, paused ? 1 : 0);
    tb_tag_u32(&t, 49152);
    tb_tag_u32(&t, 0xFFFFFFFFU);
    tb_tag_u32(&t, 8192);
    tb_tag_u32(&t, 0);
    tb_u8(&t, PA_TAG_CVOLUME);
    tb_u8(&t, 2);
    tb_be32(&t, PA_VOLUME_NORM);
    tb_be32(&t, PA_VOLUME_NORM);
    for (int i = 0; i < 7; i++) tb_tag_bool(&t, 0);
    tb_tag_bool(&t, 0);
    tb_tag_bool(&t, 1);
    tb_proplist_begin(&t);
    tb_proplist_kv(&t, "media.name", "Swampbox");
    tb_proplist_kv(&t, "media.role", "music");
    tb_proplist_end(&t);
    tb_tag_bool(&t, 0);
    tb_tag_bool(&t, 0);
    tb_tag_bool(&t, 0);
    tb_tag_bool(&t, 0);
    tb_tag_bool(&t, 0);

    if (send_pkt(fd, 0xFFFFFFFFU, t.buf, (uint32_t)t.len) != 0 ||
        recv_pkt(fd, &rchan, rbuf, sizeof(rbuf), &rlen) != 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse CREATE_PLAYBACK_STREAM I/O failed");
        close(fd);
        return NULL;
    }
    pos = 0;
    uint32_t stream_chan = 0, stream_idx = 0, req_bytes = 0;
    if (parse_u32(rbuf, rlen, &pos, &cmd) != 0 || cmd != PA_CMD_REPLY ||
        parse_u32(rbuf, rlen, &pos, &tag) != 0 ||
        parse_u32(rbuf, rlen, &pos, &stream_chan) != 0 ||
        parse_u32(rbuf, rlen, &pos, &stream_idx) != 0 ||
        parse_u32(rbuf, rlen, &pos, &req_bytes) != 0) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse CREATE_PLAYBACK_STREAM rejected");
        close(fd);
        return NULL;
    }

    sb_pw_out_t *pw = calloc(1, sizeof(*pw));
    if (!pw) {
        close(fd);
        return NULL;
    }
    pw->sock_fd = fd;
    pw->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    pw->stream_chan = stream_chan;
    pw->initial_credit = req_bytes;
    pw->sample_rate = sample_rate;
    pw->next_tag = 4;
    pw->viz_tap = viz_tap;

    if (!sb_ring_init(&pw->ring, 32768)) {
        if (pw->wake_fd >= 0) close(pw->wake_fd);
        close(fd);
        free(pw);
        return NULL;
    }

    pthread_mutex_init(&pw->dsp_mu, NULL);
    if (initial_dsp) {
        pw->dsp_params = *initial_dsp;
    } else {
        memset(&pw->dsp_params, 0, sizeof(pw->dsp_params));
        pw->dsp_params.target_gain = 1.0f;
    }
    atomic_init(&pw->dsp_version, 1);
    atomic_init(&pw->played_frames, 0);
    atomic_init(&pw->paused, paused);
    atomic_init(&pw->want_flush, false);
    atomic_init(&pw->stop_flag, false);
    atomic_init(&pw->broken, false);
    sb_rt_dsp_init(&pw->rt_dsp, &pw->dsp_params, 1);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    if (pthread_create(&pw->io_thread, &attr, pulse_io_thread, pw) != 0) {
        pthread_attr_destroy(&attr);
        sb_ring_free(&pw->ring);
        pthread_mutex_destroy(&pw->dsp_mu);
        if (pw->wake_fd >= 0) close(pw->wake_fd);
        close(fd);
        free(pw);
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "pulse io thread failed");
        return NULL;
    }
    pthread_attr_destroy(&attr);
    pw->thread_started = true;
    SB_INFO("audio", "opened direct pipewire-pulse stream (%u Hz, idx=%u)", sample_rate, stream_idx);
    return pw;
}

void sb_pw_close(sb_pw_out_t *pw) {
    if (!pw) return;
    atomic_store_explicit(&pw->stop_flag, true, memory_order_release);
    wake_io(pw);
    if (pw->thread_started) {
        pthread_join(pw->io_thread, NULL);
        pw->thread_started = false;
    }
    if (pw->sock_fd >= 0) {
        tbuf_t t = { .len = 0 };
        tb_tag_u32(&t, PA_CMD_DELETE_PLAYBACK_STREAM);
        tb_tag_u32(&t, pw->next_tag++);
        tb_tag_u32(&t, pw->stream_chan);
        (void)send_pkt(pw->sock_fd, 0xFFFFFFFFU, t.buf, (uint32_t)t.len);
        close(pw->sock_fd);
        pw->sock_fd = -1;
    }
    if (pw->wake_fd >= 0) {
        close(pw->wake_fd);
        pw->wake_fd = -1;
    }
    sb_ring_free(&pw->ring);
    pthread_mutex_destroy(&pw->dsp_mu);
    free(pw);
}

void sb_pw_set_active(sb_pw_out_t *pw, bool active) {
    if (!pw) return;
    atomic_store_explicit(&pw->paused, !active, memory_order_release);
    wake_io(pw);
}

void sb_pw_update_dsp(sb_pw_out_t *pw, const sb_dsp_params_t *params) {
    if (!pw || !params) return;
    pthread_mutex_lock(&pw->dsp_mu);
    pw->dsp_params = *params;
    pthread_mutex_unlock(&pw->dsp_mu);
    atomic_fetch_add_explicit(&pw->dsp_version, 1, memory_order_release);
}

void sb_pw_clear_ring(sb_pw_out_t *pw) {
    if (!pw) return;
    sb_ring_clear(&pw->ring);
    atomic_store_explicit(&pw->want_flush, true, memory_order_release);
    wake_io(pw);
}

uint32_t sb_pw_sample_rate(const sb_pw_out_t *pw) {
    return pw ? pw->sample_rate : 48000U;
}

sb_ring_t *sb_pw_ring(sb_pw_out_t *pw) {
    return pw ? &pw->ring : NULL;
}

uint64_t sb_pw_played_frames(const sb_pw_out_t *pw) {
    return pw ? atomic_load_explicit(&pw->played_frames, memory_order_acquire) : 0;
}

void sb_pw_set_played_frames(sb_pw_out_t *pw, uint64_t frames) {
    if (!pw) return;
    atomic_store_explicit(&pw->played_frames, frames, memory_order_release);
}

bool sb_pw_is_alive(const sb_pw_out_t *pw) {
    return pw && !atomic_load_explicit(&pw->broken, memory_order_acquire);
}
