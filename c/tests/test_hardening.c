#include "audio/decode.h"
#include "audio/demux.h"
#include "audio/dsp.h"
#include "audio/player.h"
#include "audio/pw.h"
#include "audio/ring.h"
#include "audio/source.h"
#include "core/buf.h"
#include "core/error.h"
#include "core/json.h"
#include "core/log.h"
#include "glint_aac.h"
#include "net/http.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* Deterministic xorshift64* PRNG for reproducible fuzzing. */
static uint64_t g_rng = 0x57A4B00512345678ULL;
static uint64_t rng_next(void) {
    uint64_t x = g_rng;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    g_rng = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* ---------- 1. glint_aac adversarial fuzzing ---------- */

static void test_glint_aac_fuzz(void) {
    glint_aac_dec_t *dec = glint_aac_new();
    assert(dec != NULL);

    float pcm[2048];
    /* Invalid args */
    assert(glint_aac_decode_raw(NULL, (const uint8_t *)"x", 1, 4, 2, pcm) < 0);
    assert(glint_aac_decode_raw(dec, NULL, 1, 4, 2, pcm) < 0);
    assert(glint_aac_decode_raw(dec, (const uint8_t *)"x", 0, 4, 2, pcm) < 0);
    assert(glint_aac_decode_raw(dec, (const uint8_t *)"x", 1, -1, 2, pcm) < 0);
    assert(glint_aac_decode_raw(dec, (const uint8_t *)"x", 1, 99, 2, pcm) < 0);
    assert(glint_aac_decode_raw(dec, (const uint8_t *)"x", 1, 4, 0, pcm) < 0);
    assert(glint_aac_decode_raw(dec, (const uint8_t *)"x", 1, 4, 3, pcm) < 0);
    assert(glint_aac_sr_index(44100) == 4);
    assert(glint_aac_sr_index(48000) == 3);
    assert(glint_aac_sr_index(12345) == -1);

    /* Boundary patterns */
    uint8_t buf[512];
    for (int pat = 0; pat < 4; pat++) {
        memset(buf, pat == 0 ? 0x00 : (pat == 1 ? 0xFF : (pat == 2 ? 0xAA : 0x55)), sizeof(buf));
        for (size_t len = 1; len <= 64; len += 7) {
            int r = glint_aac_decode_raw(dec, buf, len, 4, 2, pcm);
            if (r > 0) {
                for (int i = 0; i < r * 2; i++) assert(isfinite(pcm[i]));
            }
        }
    }

    /* 4,000 mutated / semi-structured AAC frames (SCE, CPE common & non-common, DSE, FIL) */
    static const int srs[] = { 3, 4, 5, 6 };
    int ok_frames = 0;
    for (int iter = 0; iter < 4000; iter++) {
        size_t len = 1 + (size_t)(rng_next() % 256);
        for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)(rng_next() & 0xFF);
        /* Bias top 3 bits toward valid element IDs so deep parser branches get hit */
        int mode = iter % 6;
        if (mode == 0) buf[0] = (uint8_t)((0 << 5) | (buf[0] & 0x1F));       /* ID_SCE */
        else if (mode == 1) buf[0] = (uint8_t)((1 << 5) | 0x01 | (buf[0] & 0x1E)); /* ID_CPE common=1 */
        else if (mode == 2) buf[0] = (uint8_t)((1 << 5) | (buf[0] & 0x1E));  /* ID_CPE common=0 */
        else if (mode == 3) buf[0] = (uint8_t)((4 << 5) | (buf[0] & 0x1F));  /* ID_DSE */
        else if (mode == 4) buf[0] = (uint8_t)((6 << 5) | (buf[0] & 0x1F));  /* ID_FIL */

        int sr_idx = srs[iter % 4];
        int ch = (iter % 3 == 0) ? 1 : 2;
        int r = glint_aac_decode_raw(dec, buf, len, sr_idx, ch, pcm);
        if (r > 0) {
            ok_frames++;
            for (int i = 0; i < r * ch; i++) {
                assert(isfinite(pcm[i]));
            }
        }
        if ((iter % 250) == 0) glint_aac_reset(dec);
    }
    (void)ok_frames;

    glint_aac_free(dec);
    fprintf(stderr, "  [hardening] glint_aac 4000-frame fuzz: OK\n");
}

/* ---------- 2. WebM & MP4 demuxer fuzzing ---------- */

static void fuzz_one_container(const uint8_t *data, size_t len) {
    sb_source_t *src = sb_source_open_mem(data, len);
    assert(src != NULL);
    sb_track_err_t err;
    sb_track_err_clear(&err);
    sb_demux_t *d = sb_demux_open(src, &err);
    if (!d) return;

    sb_buf_t pkt;
    sb_buf_init(&pkt);
    for (int i = 0; i < 32; i++) {
        int r = sb_demux_next_packet(d, &pkt, &err);
        if (r <= 0) break;
    }
    double actual = 0.0;
    (void)sb_demux_seek(d, 1.5, &actual, &err);
    (void)sb_demux_next_packet(d, &pkt, &err);
    (void)sb_demux_seek(d, 999999.0, &actual, &err);
    (void)sb_demux_seek(d, 0.0, &actual, &err);
    sb_buf_free(&pkt);
    sb_demux_free(d);
}

static void test_demux_fuzz(void) {
    /* Minimal EBML/WebM header seed & MP4 ftyp/moov seed */
    static const uint8_t webm_seed[] = {
        0x1A, 0x45, 0xDF, 0xA3, 0x9F, 0x42, 0x86, 0x81, 0x01,
        0x42, 0x82, 0x84, 'w', 'e', 'b', 'm',
        0x18, 0x53, 0x80, 0x67, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        0x16, 0x54, 0xAE, 0x6B, 0x90, 0xAE, 0x8E, 0xD7, 0x81, 0x01,
        0x83, 0x81, 0x02, 0x86, 0x86, 'A', '_', 'O', 'P', 'U', 'S',
        0x1F, 0x43, 0xB6, 0x75, 0x88, 0xE7, 0x81, 0x00, 0xA3, 0x84, 0x81, 0x00, 0x00, 0x80
    };
    static const uint8_t mp4_seed[] = {
        0x00, 0x00, 0x00, 0x18, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm',
        0x00, 0x00, 0x02, 0x00, 'i', 's', 'o', 'm', 'm', 'p', '4', '1',
        0x00, 0x00, 0x00, 0x20, 'm', 'o', 'o', 'v',
        0x00, 0x00, 0x00, 0x18, 't', 'r', 'a', 'k',
        0x00, 0x00, 0x00, 0x10, 'm', 'd', 'i', 'a',
        0x00, 0x00, 0x00, 0x08, 'm', 'i', 'n', 'f'
    };

    /* Truncations of both seeds */
    for (size_t i = 0; i <= sizeof(webm_seed); i++) fuzz_one_container(webm_seed, i);
    for (size_t i = 0; i <= sizeof(mp4_seed); i++) fuzz_one_container(mp4_seed, i);

    /* Pathological MP4 box sizes (0, 1 + huge 64-bit size, 0xFFFFFFFF) */
    uint8_t bad_mp4[48];
    memset(bad_mp4, 0, sizeof(bad_mp4));
    memcpy(bad_mp4, mp4_seed, 24);
    /* box size = 1 (64-bit ext) with 0xFFFFFFFFFFFFFFFF */
    bad_mp4[24] = 0; bad_mp4[25] = 0; bad_mp4[26] = 0; bad_mp4[27] = 1;
    memcpy(bad_mp4 + 28, "moov", 4);
    memset(bad_mp4 + 32, 0xFF, 8);
    fuzz_one_container(bad_mp4, sizeof(bad_mp4));

    /* 2,000 random / mutated WebM & MP4 buffers */
    uint8_t buf[512];
    for (int iter = 0; iter < 2000; iter++) {
        size_t len = 1 + (size_t)(rng_next() % sizeof(buf));
        if (iter % 3 == 0) {
            len = sizeof(webm_seed) + (size_t)(rng_next() % 128);
            memcpy(buf, webm_seed, sizeof(webm_seed));
            for (size_t i = sizeof(webm_seed); i < len; i++) buf[i] = (uint8_t)(rng_next() & 0xFF);
            for (int f = 0; f < 4; f++) buf[rng_next() % len] ^= (uint8_t)(1U << (rng_next() % 8));
        } else if (iter % 3 == 1) {
            len = sizeof(mp4_seed) + (size_t)(rng_next() % 128);
            memcpy(buf, mp4_seed, sizeof(mp4_seed));
            for (size_t i = sizeof(mp4_seed); i < len; i++) buf[i] = (uint8_t)(rng_next() & 0xFF);
            for (int f = 0; f < 4; f++) buf[rng_next() % len] ^= (uint8_t)(1U << (rng_next() % 8));
        } else {
            for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)(rng_next() & 0xFF);
        }
        fuzz_one_container(buf, len);
    }
    fprintf(stderr, "  [hardening] WebM/MP4 demuxer 2000-case fuzz: OK\n");
}

/* ---------- 3. JSON parser adversarial fuzzing ---------- */

static void test_json_fuzz(void) {
    static const char *const cases[] = {
        "", " ", "null", "true", "false", "0", "-0", "1e99999", "-1e99999",
        "999999999999999999999999999999999999", "-99999999999999999999999999",
        "\"\\uD800\"", "\"\\uDC00\"", "\"\\uD800\\u0041\"", "\"\\uD83D\\uDE00\"",
        "\"\\uZZZZ\"", "\"unterminated", "{\"a\":}", "[1,2,]", "{\"a\":1,\"a\":2}",
        "{\"\\u0000\":\"x\"}", "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[["
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sb_arena_t a;
        sb_arena_init(&a, 2048);
        char err[64];
        (void)sb_json_parse(&a, cases[i], strlen(cases[i]), err, sizeof(err));
        sb_arena_free(&a);
    }

    /* Deeply nested objects/arrays (> 256 deep must reject cleanly without stack overflow) */
    char deep[600];
    for (int i = 0; i < 300; i++) deep[i] = '[';
    for (int i = 0; i < 300; i++) deep[300 + i] = ']';
    sb_arena_t da;
    sb_arena_init(&da, 4096);
    assert(sb_json_parse(&da, deep, sizeof(deep), NULL, 0) == NULL);
    sb_arena_free(&da);

    /* 2,000 random / mutated JSON inputs including embedded NULs */
    char buf[256];
    static const char alpha[] = "{}[]:,\"\\0123456789truefalsn.-+eE \t\r\nuD800\0";
    for (int iter = 0; iter < 2000; iter++) {
        size_t len = 1 + (size_t)(rng_next() % sizeof(buf));
        for (size_t i = 0; i < len; i++) {
            buf[i] = (iter % 2 == 0)
                         ? alpha[rng_next() % (sizeof(alpha) - 1)]
                         : (char)(rng_next() & 0xFF);
        }
        sb_arena_t a;
        sb_arena_init(&a, 1024);
        sb_json_t *v = sb_json_parse(&a, buf, len, NULL, 0);
        if (v) {
            (void)sb_json_ptr(v, "/a/0/b");
        }
        sb_arena_free(&a);
    }
    fprintf(stderr, "  [hardening] JSON parser 2000-case fuzz + depth guard: OK\n");
}

/* ---------- 4. Hostile HTTP & Range source failure / cancel tests ---------- */

typedef struct {
    int listen_fd;
    uint16_t port;
    atomic_bool stop;
    pthread_t th;
} hostile_srv_t;

static void *hostile_srv_fn(void *arg) {
    hostile_srv_t *s = (hostile_srv_t *)arg;
    while (!atomic_load(&s->stop)) {
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        char req[1024];
        ssize_t n = recv(cfd, req, sizeof(req) - 1, 0);
        if (n <= 0) { close(cfd); continue; }
        req[n] = '\0';

        if (strstr(req, "GET /rst ")) {
            /* Abrupt close without response */
            close(cfd);
        } else if (strstr(req, "GET /garbled ")) {
            const char *r = "NOT_HTTP\r\n\r\n";
            (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
            close(cfd);
        } else if (strstr(req, "GET /badchunk ")) {
            const char *r = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\nZZZZ\r\nabc\r\n";
            (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
            close(cfd);
        } else if (strstr(req, "GET /expire_mid ")) {
            if (strstr(req, "bytes=0-")) {
                char hdr[256];
                snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 206 Partial Content\r\n"
                         "Content-Range: bytes 0-15/262144\r\n"
                         "Content-Length: 16\r\nConnection: close\r\n\r\n");
                (void)send(cfd, hdr, strlen(hdr), MSG_NOSIGNAL);
                uint8_t z[16] = {0};
                (void)send(cfd, z, sizeof(z), MSG_NOSIGNAL);
            } else {
                const char *r = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
            }
            close(cfd);
        } else if (strstr(req, "GET /err500 ")) {
            const char *r = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 4\r\nConnection: close\r\n\r\nboom";
            (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
            close(cfd);
        } else if (strstr(req, "GET /slow ")) {
            const char *r = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-65535/65536\r\nContent-Length: 65536\r\nConnection: close\r\n\r\n";
            (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
            for (int i = 0; i < 40 && !atomic_load(&s->stop); i++) {
                usleep(50000);
                uint8_t b = 0;
                if (send(cfd, &b, 1, MSG_NOSIGNAL) <= 0) break;
            }
            close(cfd);
        } else {
            const char *r = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
            close(cfd);
        }
    }
    return NULL;
}

static void *cancel_later_fn(void *arg) {
    sb_cancel_tok_t *tok = (sb_cancel_tok_t *)arg;
    usleep(80000);
    sb_cancel_trigger(tok);
    sb_cancel_unref(tok);
    return NULL;
}

static void test_http_edge_cases(void) {
    hostile_srv_t s;
    memset(&s, 0, sizeof(s));
    s.listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(s.listen_fd >= 0);
    int one = 1;
    setsockopt(s.listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(s.listen_fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
    assert(listen(s.listen_fd, 16) == 0);
    socklen_t sl = sizeof(sin);
    assert(getsockname(s.listen_fd, (struct sockaddr *)&sin, &sl) == 0);
    s.port = ntohs(sin.sin_port);
    atomic_init(&s.stop, false);
    assert(pthread_create(&s.th, NULL, hostile_srv_fn, &s) == 0);

    sb_http_t *http = sb_http_new();
    assert(http != NULL);

    char url[128];
    const char *bad_paths[] = { "/rst", "/garbled", "/badchunk" };
    for (size_t i = 0; i < 3; i++) {
        snprintf(url, sizeof(url), "http://127.0.0.1:%u%s", (unsigned)s.port, bad_paths[i]);
        sb_http_req_t req = { .method = "GET", .url = url, .timeout_ms = 2000 };
        sb_http_resp_t resp;
        bool ok = sb_http_send(http, &req, &resp);
        assert(!ok);
        sb_http_resp_free(&resp);
    }

    /* Mid-stream 403 expiration classification */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/expire_mid", (unsigned)s.port);
    sb_cancel_tok_t *tok = sb_cancel_new();
    sb_track_err_t terr;
    sb_track_err_clear(&terr);
    sb_source_t *src = sb_source_open_http(http, url, "SwampboxTest/1.0", tok, &terr);
    assert(src != NULL);
    uint8_t tmp[32];
    assert(sb_source_read(src, tmp, 16, &terr) == 16);
    /* Force a second range fetch past cached 16 bytes -> server replies 403 */
    assert(sb_source_seek(src, 131072, &terr));
    assert(sb_source_read(src, tmp, 16, &terr) < 0);
    assert(terr.kind == SB_TRACK_EXPIRED);
    sb_source_close(src);
    sb_cancel_unref(tok);

    /* HTTP 500 -> SB_TRACK_FAILED */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/err500", (unsigned)s.port);
    tok = sb_cancel_new();
    sb_track_err_clear(&terr);
    src = sb_source_open_http(http, url, "SwampboxTest/1.0", tok, &terr);
    assert(src == NULL && terr.kind == SB_TRACK_FAILED);
    sb_cancel_unref(tok);

    /* Mid-flight cancellation during slow response */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/slow", (unsigned)s.port);
    tok = sb_cancel_new();
    pthread_t cth;
    assert(pthread_create(&cth, NULL, cancel_later_fn, sb_cancel_ref(tok)) == 0);
    sb_track_err_clear(&terr);
    src = sb_source_open_http(http, url, "SwampboxTest/1.0", tok, &terr);
    pthread_join(cth, NULL);
    if (src) sb_source_close(src);
    assert(terr.kind == SB_TRACK_CANCELLED || sb_cancel_is_set(tok));
    sb_cancel_unref(tok);

    sb_http_free(http);
    atomic_store(&s.stop, true);
    shutdown(s.listen_fd, SHUT_RDWR);
    close(s.listen_fd);
    pthread_join(s.th, NULL);
    fprintf(stderr, "  [hardening] hostile HTTP / 403 mid-stream / 500 / cancel: OK\n");
}

/* ---------- 5. Resampler + crossfade + RT DSP stress ---------- */

static void test_resampler_and_crossfade_stress(void) {
    sb_resampler_t rs;
    assert(sb_resampler_init(&rs, 44100));
    float *out = NULL;
    size_t out_len = 0, out_cap = 0;

    sb_eq_config_t eq;
    sb_eq_config_init(&eq);
    eq.enabled = true;
    for (int i = 0; i < 10; i++) eq.bands[i] = (i % 2 == 0) ? 3.5 : -2.5;
    sb_dsp_params_t dp;
    sb_dsp_params_build(&dp, &eq, 85, false, true, -6.0, true, 48000);
    sb_rt_dsp_t rt;
    sb_rt_dsp_init(&rt, &dp, 1);

    float in_blk[2048];
    float mix_out[4096];
    uint64_t mixed = 0;
    const uint64_t total_fade = 48000 * 4;
    for (int b = 0; b < 200; b++) {
        for (int i = 0; i < 1024; i++) {
            double t = (double)(b * 1024 + i) / 44100.0;
            in_blk[i * 2] = (float)(0.5 * sin(2.0 * 3.14159265358979323846 * 440.0 * t));
            in_blk[i * 2 + 1] = (float)(0.5 * cos(2.0 * 3.14159265358979323846 * 880.0 * t));
        }
        out_len = 0;
        assert(sb_resampler_process(&rs, in_blk, 2048, &out, &out_len, &out_cap));
        assert(out_len > 0 && out_len <= 4096);
        size_t n = sb_mix_crossfade_frames(out, out_len, out, out_len,
                                           mix_out, mixed, total_fade, 1.2f);
        mixed += n;
        sb_rt_dsp_process_interleaved(&rt, mix_out, n * 2);
        for (size_t i = 0; i < n * 2; i++) {
            assert(isfinite(mix_out[i]));
            assert(fabsf(mix_out[i]) < 4.0f);
        }
    }
    free(out);
    sb_resampler_free(&rs);
    fprintf(stderr, "  [hardening] 44.1->48 kHz resampler + crossfade + 10-band EQ stress: OK\n");
}

/* ---------- 6. Concurrent SPSC ring stress ---------- */

typedef struct {
    sb_ring_t ring;
    atomic_bool done;
    atomic_uint_fast64_t popped_total;
} ring_stress_t;

static void *ring_consumer_fn(void *arg) {
    ring_stress_t *rs = (ring_stress_t *)arg;
    float buf[512];
    float last = -1.0f;
    while (!atomic_load_explicit(&rs->done, memory_order_acquire) ||
           sb_ring_avail_read(&rs->ring) > 0) {
        size_t want = 16 + (size_t)(rng_next() % 496);
        size_t n = sb_ring_pop(&rs->ring, buf, want);
        for (size_t i = 0; i < n; i++) {
            assert(buf[i] > last);
            last = buf[i];
        }
        atomic_fetch_add_explicit(&rs->popped_total, n, memory_order_relaxed);
        if (n == 0) usleep(100);
    }
    return NULL;
}

static void test_ring_concurrent_soak(void) {
    ring_stress_t rs;
    assert(sb_ring_init(&rs.ring, 4096));
    atomic_init(&rs.done, false);
    atomic_init(&rs.popped_total, 0);

    pthread_t th;
    assert(pthread_create(&th, NULL, ring_consumer_fn, &rs) == 0);

    const uint64_t TOTAL = 1000000ULL;
    float buf[256];
    uint64_t pushed = 0;
    while (pushed < TOTAL) {
        size_t chunk = (TOTAL - pushed) < 256 ? (size_t)(TOTAL - pushed) : 256;
        for (size_t i = 0; i < chunk; i++) buf[i] = (float)(pushed + i);
        size_t off = 0;
        while (off < chunk) {
            size_t w = sb_ring_push(&rs.ring, buf + off, chunk - off);
            off += w;
            if (w == 0) usleep(50);
        }
        pushed += chunk;
    }
    atomic_store_explicit(&rs.done, true, memory_order_release);
    pthread_join(th, NULL);
    assert(atomic_load(&rs.popped_total) == TOTAL);
    sb_ring_free(&rs.ring);
    fprintf(stderr, "  [hardening] concurrent lock-free SPSC ring (1M samples): OK\n");
}

/* ---------- 7. Direct pipewire-pulse v16 mock socket + disconnect detection ---------- */

static void m_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static uint32_t m_get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static int m_read_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n > 0) { p += n; len -= (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
    return 0;
}
static int m_send_pkt(int fd, uint32_t chan, const void *pl, uint32_t len) {
    uint8_t hdr[20];
    memset(hdr, 0, sizeof(hdr));
    m_put_be32(hdr, len);
    m_put_be32(hdr + 4, chan);
    if (send(fd, hdr, 20, MSG_NOSIGNAL) != 20) return -1;
    if (len > 0 && send(fd, pl, len, MSG_NOSIGNAL) != (ssize_t)len) return -1;
    return 0;
}

typedef struct {
    int lfd;
    atomic_bool drop_now;
    atomic_uint_fast64_t audio_bytes;
    atomic_bool saw_cork;
    atomic_bool saw_flush;
    pthread_t th;
} mock_pulse_t;

static void *mock_pulse_fn(void *arg) {
    mock_pulse_t *mp = (mock_pulse_t *)arg;
    int cfd = accept(mp->lfd, NULL, NULL);
    if (cfd < 0) return NULL;

    uint8_t hdr[20], pl[16384];
    for (;;) {
        if (atomic_load(&mp->drop_now)) break;
        struct timeval tv = { .tv_sec = 0, .tv_usec = 20000 };
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ssize_t n = recv(cfd, hdr, 20, MSG_WAITALL);
        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            break;
        }
        uint32_t len = m_get_be32(hdr);
        uint32_t chan = m_get_be32(hdr + 4);
        if (len > sizeof(pl)) break;
        if (len > 0 && m_read_all(cfd, pl, len) != 0) break;

        if (chan == 0xFFFFFFFFU && len >= 10 && pl[0] == 'L' && pl[5] == 'L') {
            uint32_t cmd = m_get_be32(pl + 1);
            uint32_t tag = m_get_be32(pl + 6);
            uint8_t rep[64];
            size_t rlen = 0;
            if (cmd == 8 /* AUTH */) {
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, 2); rlen += 4;
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, tag); rlen += 4;
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, 16); rlen += 4;
                (void)m_send_pkt(cfd, 0xFFFFFFFFU, rep, (uint32_t)rlen);
            } else if (cmd == 9 /* SET_CLIENT_NAME */) {
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, 2); rlen += 4;
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, tag); rlen += 4;
                (void)m_send_pkt(cfd, 0xFFFFFFFFU, rep, (uint32_t)rlen);
            } else if (cmd == 3 /* CREATE_PLAYBACK_STREAM */) {
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, 2); rlen += 4;
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, tag); rlen += 4;
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, 0); rlen += 4;     /* chan=0 */
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, 42); rlen += 4;    /* idx=42 */
                rep[rlen++] = 'L'; m_put_be32(rep + rlen, 16384); rlen += 4; /* credit */
                (void)m_send_pkt(cfd, 0xFFFFFFFFU, rep, (uint32_t)rlen);
            } else if (cmd == 22 /* CORK */) {
                atomic_store(&mp->saw_cork, true);
            } else if (cmd == 25 /* FLUSH */) {
                atomic_store(&mp->saw_flush, true);
            }
        } else if (chan == 0) {
            atomic_fetch_add(&mp->audio_bytes, len);
            /* Replenish credit via PA_CMD_REQUEST (61) */
            uint8_t req[20];
            size_t rlen = 0;
            req[rlen++] = 'L'; m_put_be32(req + rlen, 61); rlen += 4;
            req[rlen++] = 'L'; m_put_be32(req + rlen, 0xFFFFFFFFU); rlen += 4;
            req[rlen++] = 'L'; m_put_be32(req + rlen, 0); rlen += 4;
            req[rlen++] = 'L'; m_put_be32(req + rlen, len); rlen += 4;
            (void)m_send_pkt(cfd, 0xFFFFFFFFU, req, (uint32_t)rlen);
        }
    }
    close(cfd);
    return NULL;
}

static void test_pw_mock_socket_reconnect(void) {
    char spath[96];
    snprintf(spath, sizeof(spath), "/tmp/sb_mock_pulse_%d.sock", (int)getpid());
    unlink(spath);

    mock_pulse_t mp;
    memset(&mp, 0, sizeof(mp));
    mp.lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(mp.lfd >= 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", spath);
    assert(bind(mp.lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(mp.lfd, 4) == 0);
    atomic_init(&mp.drop_now, false);
    atomic_init(&mp.audio_bytes, 0);
    atomic_init(&mp.saw_cork, false);
    atomic_init(&mp.saw_flush, false);
    assert(pthread_create(&mp.th, NULL, mock_pulse_fn, &mp) == 0);

    const char *old_ps = getenv("PULSE_SERVER");
    char saved_ps[256] = {0};
    if (old_ps) snprintf(saved_ps, sizeof(saved_ps), "%s", old_ps);
    char env_val[160];
    snprintf(env_val, sizeof(env_val), "unix:%s", spath);
    setenv("PULSE_SERVER", env_val, 1);

    sb_err_t err;
    sb_err_clear(&err);
    sb_pw_out_t *pw = sb_pw_open(48000, NULL, false, NULL, &err);
    assert(pw != NULL);
    assert(sb_pw_is_alive(pw));

    /* Push stereo PCM frames and verify mock server receives them */
    float samples[2048];
    for (int i = 0; i < 2048; i++) samples[i] = 0.25f;
    assert(sb_ring_push(sb_pw_ring(pw), samples, 2048) == 2048);
    for (int i = 0; i < 50 && atomic_load(&mp.audio_bytes) < 2048 * sizeof(float); i++) {
        usleep(10000);
    }
    assert(atomic_load(&mp.audio_bytes) >= 2048 * sizeof(float));
    assert(sb_pw_played_frames(pw) >= 1024);

    /* Exercise flush + cork */
    sb_pw_clear_ring(pw);
    sb_pw_set_active(pw, false);
    for (int i = 0; i < 50 && (!atomic_load(&mp.saw_cork) || !atomic_load(&mp.saw_flush)); i++) {
        usleep(10000);
    }
    assert(atomic_load(&mp.saw_cork));
    assert(atomic_load(&mp.saw_flush));
    assert(sb_pw_is_alive(pw));

    /* Simulate PipeWire restart / abrupt server drop -> sb_pw_is_alive must flip false */
    atomic_store(&mp.drop_now, true);
    pthread_join(mp.th, NULL);
    for (int i = 0; i < 50 && sb_pw_is_alive(pw); i++) {
        usleep(10000);
    }
    assert(!sb_pw_is_alive(pw));

    sb_pw_close(pw);
    close(mp.lfd);
    unlink(spath);
    if (saved_ps[0]) setenv("PULSE_SERVER", saved_ps, 1);
    else unsetenv("PULSE_SERVER");
    fprintf(stderr, "  [hardening] direct pipewire-pulse v16 stream/cork/flush/disconnect: OK\n");
}

/* ---------- 8. End-to-end sb_player_t mid-crossfade seek/skip + live pulse reconnect ---------- */

static void h_ebml_elem(sb_buf_t *b, uint32_t id, const void *payload, size_t plen) {
    if (id > 0x00FFFFFFU) { uint8_t x[4] = { (uint8_t)(id>>24),(uint8_t)(id>>16),(uint8_t)(id>>8),(uint8_t)id }; sb_buf_append(b, x, 4); }
    else if (id > 0xFFFFU) { uint8_t x[3] = { (uint8_t)(id>>16),(uint8_t)(id>>8),(uint8_t)id }; sb_buf_append(b, x, 3); }
    else if (id > 0xFFU) { uint8_t x[2] = { (uint8_t)(id>>8),(uint8_t)id }; sb_buf_append(b, x, 2); }
    else { uint8_t x = (uint8_t)id; sb_buf_append(b, &x, 1); }

    if (plen < 0x7FU) { uint8_t s = (uint8_t)(0x80U | plen); sb_buf_append(b, &s, 1); }
    else if (plen < 0x3FFFU) { uint8_t s[2] = { (uint8_t)(0x40U | (plen >> 8)), (uint8_t)(plen & 0xFFU) }; sb_buf_append(b, s, 2); }
    else { uint8_t s[4] = { (uint8_t)(0x10U | (plen >> 24)), (uint8_t)((plen >> 16) & 0xFFU), (uint8_t)((plen >> 8) & 0xFFU), (uint8_t)(plen & 0xFFU) }; sb_buf_append(b, s, 4); }
    if (plen > 0) sb_buf_append(b, payload, plen);
}

static void h_ebml_uint(sb_buf_t *b, uint32_t id, uint64_t val) {
    uint8_t raw[8];
    for (int i = 0; i < 8; i++) raw[i] = (uint8_t)(val >> (56 - i * 8));
    int start = 0;
    while (start < 7 && raw[start] == 0) start++;
    h_ebml_elem(b, id, raw + start, (size_t)(8 - start));
}

static void write_synthetic_opus_webm(const char *path, int num_clusters_1s) {
    sb_buf_t ebml, info, tracks, te, audio, seg, file;
    sb_buf_init(&ebml); sb_buf_init(&info); sb_buf_init(&tracks);
    sb_buf_init(&te); sb_buf_init(&audio); sb_buf_init(&seg); sb_buf_init(&file);

    sb_buf_t dt; sb_buf_init(&dt);
    h_ebml_elem(&dt, 0x4282, "webm", 4);
    h_ebml_elem(&ebml, 0x1A45DFA3U, dt.data, dt.len);
    sb_buf_free(&dt);

    h_ebml_uint(&info, 0x2AD7B1U, 1000000ULL);
    double dur = (double)(num_clusters_1s * 1000);
    uint64_t dur_u = 0; memcpy(&dur_u, &dur, 8);
    uint8_t dur_be[8]; for (int i = 0; i < 8; i++) dur_be[i] = (uint8_t)(dur_u >> (56 - i * 8));
    h_ebml_elem(&info, 0x4489U, dur_be, 8);

    uint8_t oh[19] = { 'O','p','u','s','H','e','a','d', 1, 2, 0x38, 0x01, 0x80, 0xBB, 0, 0, 0, 0, 0 };
    double sr = 48000.0; uint64_t sr_u = 0; memcpy(&sr_u, &sr, 8);
    uint8_t sr_be[8]; for (int i = 0; i < 8; i++) sr_be[i] = (uint8_t)(sr_u >> (56 - i * 8));
    h_ebml_elem(&audio, 0xB5U, sr_be, 8);
    h_ebml_uint(&te, 0xD7U, 1);
    h_ebml_uint(&te, 0x83U, 2);
    h_ebml_elem(&te, 0x86U, "A_OPUS", 6);
    h_ebml_elem(&te, 0x63A2U, oh, sizeof(oh));
    h_ebml_elem(&te, 0xE1U, audio.data, audio.len);
    h_ebml_elem(&tracks, 0xAEU, te.data, te.len);

    h_ebml_elem(&seg, 0x1549A966U, info.data, info.len);
    h_ebml_elem(&seg, 0x1654AE6BU, tracks.data, tracks.len);

    /* Each 1s cluster holds 50 x 20ms valid Opus DTX/silence packets (0xF8 0xFF 0xFE) */
    for (int sec = 0; sec < num_clusters_1s; sec++) {
        sb_buf_t cl; sb_buf_init(&cl);
        h_ebml_uint(&cl, 0xE7U, (uint64_t)(sec * 1000));
        for (int f = 0; f < 50; f++) {
            int16_t rel = (int16_t)(f * 20);
            uint8_t blk[7] = {
                0x81, (uint8_t)((rel >> 8) & 0xFF), (uint8_t)(rel & 0xFF), 0x80,
                0xF8, 0xFF, 0xFE
            };
            h_ebml_elem(&cl, 0xA3U, blk, sizeof(blk));
        }
        h_ebml_elem(&seg, 0x1F43B675U, cl.data, cl.len);
        sb_buf_free(&cl);
    }

    sb_buf_append(&file, ebml.data, ebml.len);
    h_ebml_elem(&file, 0x18538067U, seg.data, seg.len);

    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(file.data, 1, file.len, fp) == file.len);
    fclose(fp);

    sb_buf_free(&ebml); sb_buf_free(&info); sb_buf_free(&tracks);
    sb_buf_free(&te); sb_buf_free(&audio); sb_buf_free(&seg); sb_buf_free(&file);
}

typedef struct {
    int lfd;
    atomic_bool stop;
    atomic_bool drop_client;
    atomic_int connect_count;
    atomic_uint_fast64_t audio_bytes;
    pthread_t th;
} multi_pulse_t;

static void *multi_pulse_fn(void *arg) {
    multi_pulse_t *mp = (multi_pulse_t *)arg;
    uint8_t hdr[20], pl[16384];
    while (!atomic_load(&mp->stop)) {
        struct timeval atv = { .tv_sec = 0, .tv_usec = 30000 };
        setsockopt(mp->lfd, SOL_SOCKET, SO_RCVTIMEO, &atv, sizeof(atv));
        int cfd = accept(mp->lfd, NULL, NULL);
        if (cfd < 0) continue;
        atomic_store(&mp->audio_bytes, 0);
        atomic_fetch_add(&mp->connect_count, 1);

        for (;;) {
            if (atomic_load(&mp->stop)) break;
            if (atomic_exchange(&mp->drop_client, false)) break;
            struct timeval tv = { .tv_sec = 0, .tv_usec = 20000 };
            setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            ssize_t n = recv(cfd, hdr, 20, MSG_WAITALL);
            if (n <= 0) {
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
                break;
            }
            uint32_t len = m_get_be32(hdr);
            uint32_t chan = m_get_be32(hdr + 4);
            if (len > sizeof(pl)) break;
            if (len > 0 && m_read_all(cfd, pl, len) != 0) break;

            if (chan == 0xFFFFFFFFU && len >= 10 && pl[0] == 'L' && pl[5] == 'L') {
                uint32_t cmd = m_get_be32(pl + 1);
                uint32_t tag = m_get_be32(pl + 6);
                uint8_t rep[64];
                size_t rlen = 0;
                if (cmd == 8) {
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, 2); rlen += 4;
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, tag); rlen += 4;
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, 16); rlen += 4;
                    (void)m_send_pkt(cfd, 0xFFFFFFFFU, rep, (uint32_t)rlen);
                } else if (cmd == 9) {
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, 2); rlen += 4;
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, tag); rlen += 4;
                    (void)m_send_pkt(cfd, 0xFFFFFFFFU, rep, (uint32_t)rlen);
                } else if (cmd == 3) {
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, 2); rlen += 4;
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, tag); rlen += 4;
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, 0); rlen += 4;
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, 7); rlen += 4;
                    rep[rlen++] = 'L'; m_put_be32(rep + rlen, 32768); rlen += 4;
                    (void)m_send_pkt(cfd, 0xFFFFFFFFU, rep, (uint32_t)rlen);
                } else if (cmd == 25 /* FLUSH */) {
                    uint8_t req[20];
                    size_t qlen = 0;
                    req[qlen++] = 'L'; m_put_be32(req + qlen, 61); qlen += 4;
                    req[qlen++] = 'L'; m_put_be32(req + qlen, 0xFFFFFFFFU); qlen += 4;
                    req[qlen++] = 'L'; m_put_be32(req + qlen, 0); qlen += 4;
                    req[qlen++] = 'L'; m_put_be32(req + qlen, 16384); qlen += 4;
                    (void)m_send_pkt(cfd, 0xFFFFFFFFU, req, (uint32_t)qlen);
                }
            } else if (chan == 0) {
                atomic_fetch_add(&mp->audio_bytes, len);
                usleep(1000);
                uint8_t req[20];
                size_t qlen = 0;
                req[qlen++] = 'L'; m_put_be32(req + qlen, 61); qlen += 4;
                req[qlen++] = 'L'; m_put_be32(req + qlen, 0xFFFFFFFFU); qlen += 4;
                req[qlen++] = 'L'; m_put_be32(req + qlen, 0); qlen += 4;
                req[qlen++] = 'L'; m_put_be32(req + qlen, len); qlen += 4;
                (void)m_send_pkt(cfd, 0xFFFFFFFFU, req, (uint32_t)qlen);
            }
        }
        close(cfd);
    }
    return NULL;
}

static void test_player_crossfade_and_reconnect(void) {
    char spath[96], fa[96], fb[96], url_a[128], url_b[128];
    snprintf(spath, sizeof(spath), "/tmp/sb_mpulse_%d.sock", (int)getpid());
    snprintf(fa, sizeof(fa), "/tmp/sb_xf_a_%d.webm", (int)getpid());
    snprintf(fb, sizeof(fb), "/tmp/sb_xf_b_%d.webm", (int)getpid());
    snprintf(url_a, sizeof(url_a), "file://%s", fa);
    snprintf(url_b, sizeof(url_b), "file://%s", fb);
    unlink(spath);
    write_synthetic_opus_webm(fa, 6);
    write_synthetic_opus_webm(fb, 6);

    multi_pulse_t mp;
    memset(&mp, 0, sizeof(mp));
    mp.lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(mp.lfd >= 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", spath);
    assert(bind(mp.lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(mp.lfd, 8) == 0);
    atomic_init(&mp.stop, false);
    atomic_init(&mp.drop_client, false);
    atomic_init(&mp.connect_count, 0);
    atomic_init(&mp.audio_bytes, 0);
    assert(pthread_create(&mp.th, NULL, multi_pulse_fn, &mp) == 0);

    const char *old_ps = getenv("PULSE_SERVER");
    char saved_ps[256] = {0};
    if (old_ps) snprintf(saved_ps, sizeof(saved_ps), "%s", old_ps);
    char env_val[160];
    snprintf(env_val, sizeof(env_val), "unix:%s", spath);
    setenv("PULSE_SERVER", env_val, 1);

    sb_http_t *http = sb_http_new();
    sb_err_t err;
    sb_err_clear(&err);
    sb_player_t *p = sb_player_spawn(http, NULL, NULL, &err);
    assert(p != NULL);

    /* 1. Mid-crossfade seek */
    assert(sb_player_set_crossfade(p, 2));
    assert(sb_player_load_url(p, "trackA", url_a, "Test/1.0", false, 3.8, true, -5.0));
    assert(sb_player_prefetch_next(p, "trackB", url_b, "Test/1.0", true, -2.0));
    usleep(250000);
    assert(sb_player_seek(p, 1.0));
    usleep(120000);

    /* 2. Mid-crossfade skip (load new track while crossfade is active) */
    assert(sb_player_load_url(p, "trackA2", url_a, "Test/1.0", false, 3.9, false, 0.0));
    assert(sb_player_prefetch_next(p, "trackB2", url_b, "Test/1.0", false, 0.0));
    usleep(200000);
    assert(sb_player_load_url(p, "trackC", url_b, "Test/1.0", false, 0.0, false, 0.0));
    for (int i = 0; i < 60 && atomic_load(&mp.audio_bytes) < 32768; i++) usleep(10000);
    assert(atomic_load(&mp.connect_count) >= 1);
    assert(atomic_load(&mp.audio_bytes) >= 32768);

    /* 3. Rapid-seek burst coalescing & seek_epoch monotonicity */
    assert(sb_player_load_url(p, "trackSeek", url_a, "Test/1.0", false, 0.0, false, 0.0));
    usleep(80000);
    /* Drain pre-seek events */
    sb_player_event_t ev;
    while (sb_player_pop_event(p, &ev)) {}
    /* Blast 25 rapid seeks across the 6s track ending at 4.0s */
    for (int i = 0; i < 25; i++) {
        double tgt = (i == 24) ? 4.0 : (double)(i % 5);
        assert(sb_player_seek(p, tgt));
    }
    uint64_t final_epoch = sb_player_seek_epoch(p);
    bool saw_final = false;
    double landed_pos = -1.0;
    for (int i = 0; i < 100 && !saw_final; i++) {
        while (sb_player_pop_event(p, &ev)) {
            if (ev.kind == SB_PEV_STATE && ev.seek_epoch == final_epoch) {
                saw_final = true;
                landed_pos = ev.position;
            }
        }
        if (!saw_final) usleep(10000);
    }
    assert(saw_final);
    assert(landed_pos >= 3.5 && landed_pos <= 4.8);

    /* 4. Live pipewire-pulse disconnect -> player.c transparently reconnects & resumes */
    char fc[96], url_c[128];
    snprintf(fc, sizeof(fc), "/tmp/sb_xf_c_%d.webm", (int)getpid());
    snprintf(url_c, sizeof(url_c), "file://%s", fc);
    write_synthetic_opus_webm(fc, 20);
    assert(sb_player_load_url(p, "trackReconn", url_c, "Test/1.0", false, 0.0, false, 0.0));
    usleep(30000);
    int before_conn = atomic_load(&mp.connect_count);
    atomic_store(&mp.drop_client, true);
    for (int i = 0; i < 150 && atomic_load(&mp.connect_count) <= before_conn; i++) usleep(15000);
    assert(atomic_load(&mp.connect_count) > before_conn);
    for (int i = 0; i < 80 && atomic_load(&mp.audio_bytes) == 0; i++) usleep(10000);
    assert(atomic_load(&mp.audio_bytes) > 0);

    /* Drain events & shut down cleanly */
    while (sb_player_pop_event(p, &ev)) {}
    sb_player_shutdown(p);
    sb_http_free(http);

    atomic_store(&mp.stop, true);
    pthread_join(mp.th, NULL);
    close(mp.lfd);
    unlink(spath);
    unlink(fa);
    unlink(fb);
    unlink(fc);
    if (saved_ps[0]) setenv("PULSE_SERVER", saved_ps, 1);
    else unsetenv("PULSE_SERVER");
    fprintf(stderr, "  [hardening] player mid-crossfade seek/skip + live pulse reconnect: OK\n");
}

int main(void) {
    sb_log_init();
    test_glint_aac_fuzz();
    test_demux_fuzz();
    test_json_fuzz();
    test_http_edge_cases();
    test_resampler_and_crossfade_stress();
    test_ring_concurrent_soak();
    test_pw_mock_socket_reconnect();
    test_player_crossfade_and_reconnect();
    printf("test_hardening: ALL PASSED (fuzz + hostile HTTP + SPSC soak + crossfade + live pulse reconnect)\n");
    return 0;
}
