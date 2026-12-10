#include "audio/decode.h"
#include "audio/demux.h"
#include "audio/dsp.h"
#include "audio/player.h"
#include "audio/ring.h"
#include "audio/source.h"
#include "audio/viz.h"
#include "core/buf.h"
#include "net/http.h"

#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void test_ring(void) {
    sb_ring_t r;
    assert(sb_ring_init(&r, 16));
    assert(sb_ring_avail_read(&r) == 0);
    assert(sb_ring_avail_write(&r) == 16);

    float in1[10];
    for (int i = 0; i < 10; i++) in1[i] = (float)i;
    assert(sb_ring_push(&r, in1, 10) == 10);
    assert(sb_ring_avail_read(&r) == 10);

    float out1[6];
    assert(sb_ring_pop(&r, out1, 6) == 6);
    for (int i = 0; i < 6; i++) assert(fabsf(out1[i] - (float)i) < 1e-6f);

    /* Wrap around */
    float in2[12];
    for (int i = 0; i < 12; i++) in2[i] = (float)(100 + i);
    assert(sb_ring_push(&r, in2, 12) == 12);
    assert(sb_ring_avail_read(&r) == 16);
    assert(sb_ring_avail_write(&r) == 0);

    float out2[16];
    assert(sb_ring_pop(&r, out2, 16) == 16);
    for (int i = 0; i < 4; i++) assert(fabsf(out2[i] - (float)(6 + i)) < 1e-6f);
    for (int i = 0; i < 12; i++) assert(fabsf(out2[4 + i] - (float)(100 + i)) < 1e-6f);

    sb_ring_free(&r);
}

static void test_dsp_and_crossfade(void) {
    sb_eq_config_t eq;
    sb_eq_config_init(&eq);
    sb_dsp_params_t p;

    /* Flat by default */
    sb_dsp_params_build(&p, &eq, 100, false, false, 0.0, true, 48000);
    assert(!p.eq_enabled && fabsf(p.target_gain - 1.0f) < 1e-6f);

    /* Attenuate-only loudness norm */
    assert(fabsf(sb_loudness_norm_gain(true, 6.0, true) - 0.5011872f) < 1e-4f);
    assert(fabsf(sb_loudness_norm_gain(true, -7.7, true) - 1.0f) < 1e-6f);
    assert(fabsf(sb_loudness_norm_gain(true, 6.0, false) - 1.0f) < 1e-6f);

    /* Muted -> 0 */
    sb_dsp_params_build(&p, &eq, 100, true, true, 6.0, true, 48000);
    assert(fabsf(p.target_gain) < 1e-6f);

    /* 10-band EQ without NaN */
    eq.enabled = true;
    eq.bands[0] = 6.0; eq.bands[5] = -4.0; eq.bands[9] = 5.0;
    eq.preamp = -1.5;
    eq.loudness = true;
    sb_dsp_params_build(&p, &eq, 80, false, true, 3.5, true, 48000);
    assert(p.band_active[0] && p.band_active[5] && p.band_active[9]);

    sb_rt_dsp_t rt;
    sb_rt_dsp_init(&rt, &p, 1);
    float buf[2048];
    for (int i = 0; i < 2048; i++) buf[i] = 0.25f;
    sb_rt_dsp_process_interleaved(&rt, buf, 2048);
    for (int i = 0; i < 2048; i++) assert(isfinite(buf[i]) && fabsf(buf[i]) <= 1.0f);

    /* Equal-power crossfade */
    float o0, i0, om, im, o1, i1;
    sb_equal_power_gains(0.0f, &o0, &i0);
    assert(fabsf(o0 - 1.0f) < 1e-6f && fabsf(i0) < 1e-6f);
    sb_equal_power_gains(0.5f, &om, &im);
    assert(fabsf(om * om + im * im - 1.0f) < 1e-5f);
    sb_equal_power_gains(1.0f, &o1, &i1);
    assert(fabsf(o1) < 1e-5f && fabsf(i1 - 1.0f) < 1e-6f);

    /* Silence detection & fade-in */
    float pcm[8] = { 0.0f, 0.0f, 0.001f, -0.002f, 0.2f, -0.1f, 0.0f, 0.0f };
    assert(sb_find_first_non_silent_frame(pcm, 8, SB_SILENCE_THRESHOLD) == 2);
    sb_apply_fade_in(pcm + 4, 4, 0, 2);
    assert(fabsf(pcm[4]) < 1e-6f && fabsf(pcm[5]) < 1e-6f);
}

static void test_visualizer(void) {
    float bass[SB_VIZ_FFT_SIZE], mid[SB_VIZ_FFT_SIZE];
    for (size_t i = 0; i < SB_VIZ_FFT_SIZE; i++) {
        bass[i] = 0.5f * sinf(2.0f * (float)M_PI * 90.0f * (float)i / 48000.0f);
        mid[i]  = 0.5f * sinf(2.0f * (float)M_PI * 2000.0f * (float)i / 48000.0f);
    }

    sb_viz_analyzer_t a;
    sb_viz_frame_t f;
    sb_viz_analyzer_init(&a);
    sb_viz_analyzer_feed(&a, bass, SB_VIZ_FFT_SIZE, 48000, &f);
    size_t bpeak = 0;
    for (size_t i = 1; i < SB_VIZ_BARS; i++) if (f.bars[i] > f.bars[bpeak]) bpeak = i;
    assert(bpeak <= 4 && f.bars[bpeak] > 40 && f.bars[SB_VIZ_BARS - 1] < 10);

    sb_viz_analyzer_init(&a);
    sb_viz_analyzer_feed(&a, mid, SB_VIZ_FFT_SIZE, 48000, &f);
    size_t mpeak = 0;
    for (size_t i = 1; i < SB_VIZ_BARS; i++) if (f.bars[i] > f.bars[mpeak]) mpeak = i;
    assert(mpeak >= 12 && mpeak <= 17 && f.bars[mpeak] > 40 && f.bars[0] < 10);

    /* Tap gating & decay */
    sb_viz_tap_t tap;
    assert(sb_viz_tap_init(&tap));
    float st[4] = { 0.05f, 0.05f, -0.05f, -0.05f };
    sb_viz_tap_push_stereo(&tap, st, 4, 0.1f);
    float out[4];
    assert(sb_viz_tap_pop_mono(&tap, out, 4) == 0);
    sb_viz_tap_set_enabled(&tap, true);
    sb_viz_tap_push_stereo(&tap, st, 4, 0.1f);
    assert(sb_viz_tap_pop_mono(&tap, out, 4) == 2);
    assert(fabsf(out[0] - 0.5f) < 1e-5f && fabsf(out[1] + 0.5f) < 1e-5f);

    for (int i = 0; i < 25; i++) sb_viz_analyzer_tick(&a, &tap, &f);
    assert(sb_viz_frame_is_silent(&f));
    sb_viz_tap_free(&tap);
}

static void test_resampler(void) {
    sb_resampler_t rs;
    assert(sb_resampler_init(&rs, 44100));
    float *chunk_out = NULL;
    size_t chunk_len = 0, chunk_cap = 0;

    float *all = calloc(60000 * 2, sizeof(float));
    size_t all_len = 0;

    for (size_t done = 0; done < 44100; ) {
        size_t n = (44100 - done) < 1024 ? (44100 - done) : 1024;
        float inp[2048];
        for (size_t i = 0; i < n; i++) {
            double t = (double)(done + i) / 44100.0;
            inp[i * 2]     = (float)sin(2.0 * M_PI * 440.0 * t);
            inp[i * 2 + 1] = (float)sin(2.0 * M_PI * 880.0 * t);
        }
        assert(sb_resampler_process(&rs, inp, n * 2, &chunk_out, &chunk_len, &chunk_cap));
        memcpy(all + all_len, chunk_out, chunk_len * sizeof(float));
        all_len += chunk_len;
        done += n;
    }

    size_t out_frames = all_len / 2;
    assert(out_frames > 47900 && out_frames < 48100);
    double time_off = -2.0 / 44100.0;
    double err_sq_l = 0.0, err_sq_r = 0.0;
    size_t cnt = 0;
    for (size_t f = 100; f < out_frames - 100; f++) {
        double t = (double)f / 48000.0 + time_off;
        double dl = all[f * 2] - sin(2.0 * M_PI * 440.0 * t);
        double dr = all[f * 2 + 1] - sin(2.0 * M_PI * 880.0 * t);
        err_sq_l += dl * dl;
        err_sq_r += dr * dr;
        cnt++;
    }
    assert(sqrt(err_sq_l / (double)cnt) < 0.005);
    assert(sqrt(err_sq_r / (double)cnt) < 0.005);

    free(all);
    free(chunk_out);
    sb_resampler_free(&rs);
}

/* ---------- Synthetic WebM & MP4 Demuxer Tests ---------- */

static void append_ebml_elem(sb_buf_t *b, uint32_t id, const void *payload, size_t plen) {
    if (id > 0x00FFFFFFU) { uint8_t x[4] = { (uint8_t)(id>>24),(uint8_t)(id>>16),(uint8_t)(id>>8),(uint8_t)id }; sb_buf_append(b, x, 4); }
    else if (id > 0xFFFFU) { uint8_t x[3] = { (uint8_t)(id>>16),(uint8_t)(id>>8),(uint8_t)id }; sb_buf_append(b, x, 3); }
    else if (id > 0xFFU) { uint8_t x[2] = { (uint8_t)(id>>8),(uint8_t)id }; sb_buf_append(b, x, 2); }
    else { uint8_t x = (uint8_t)id; sb_buf_append(b, &x, 1); }

    if (plen < 0x7FU) { uint8_t s = (uint8_t)(0x80U | plen); sb_buf_append(b, &s, 1); }
    else { uint8_t s[2] = { (uint8_t)(0x40U | (plen >> 8)), (uint8_t)(plen & 0xFFU) }; sb_buf_append(b, s, 2); }
    if (plen > 0) sb_buf_append(b, payload, plen);
}

static void append_ebml_uint(sb_buf_t *b, uint32_t id, uint64_t val) {
    uint8_t raw[8];
    for (int i = 0; i < 8; i++) raw[i] = (uint8_t)(val >> (56 - i * 8));
    int start = 0;
    while (start < 7 && raw[start] == 0) start++;
    append_ebml_elem(b, id, raw + start, (size_t)(8 - start));
}

static void test_demux_webm_synthetic(void) {
    sb_buf_t ebml, info, tracks, te, audio, c1, c2, seg, file;
    sb_buf_init(&ebml); sb_buf_init(&info); sb_buf_init(&tracks);
    sb_buf_init(&te); sb_buf_init(&audio); sb_buf_init(&c1);
    sb_buf_init(&c2); sb_buf_init(&seg); sb_buf_init(&file);

    sb_buf_t dt; sb_buf_init(&dt);
    append_ebml_elem(&dt, 0x4282, "webm", 4);
    append_ebml_elem(&ebml, 0x1A45DFA3U, dt.data, dt.len);
    sb_buf_free(&dt);

    /* Info: scale=1000000, duration=4000.0 */
    append_ebml_uint(&info, 0x2AD7B1U, 1000000ULL);
    double dur = 4000.0; uint64_t dur_u = 0; memcpy(&dur_u, &dur, 8);
    uint8_t dur_be[8]; for (int i = 0; i < 8; i++) dur_be[i] = (uint8_t)(dur_u >> (56 - i * 8));
    append_ebml_elem(&info, 0x4489U, dur_be, 8);

    /* Tracks: Opus pre_skip=312 */
    uint8_t oh[19] = { 'O','p','u','s','H','e','a','d', 1, 2, 0x38, 0x01, 0x80, 0xBB, 0, 0, 0, 0, 0 };
    double sr = 48000.0; uint64_t sr_u = 0; memcpy(&sr_u, &sr, 8);
    uint8_t sr_be[8]; for (int i = 0; i < 8; i++) sr_be[i] = (uint8_t)(sr_u >> (56 - i * 8));
    append_ebml_elem(&audio, 0xB5U, sr_be, 8);
    append_ebml_uint(&te, 0xD7U, 1);
    append_ebml_uint(&te, 0x83U, 2);
    append_ebml_elem(&te, 0x86U, "A_OPUS", 6);
    append_ebml_elem(&te, 0x63A2U, oh, sizeof(oh));
    append_ebml_elem(&te, 0xE1U, audio.data, audio.len);
    append_ebml_elem(&tracks, 0xAEU, te.data, te.len);

    /* Cluster 1 (ts=0): unlaced + Xiph + Fixed */
    append_ebml_uint(&c1, 0xE7U, 0);
    const uint8_t b0[] = { 0x81, 0x00, 0x00, 0x00, 'F', '0' };
    const uint8_t b1[] = { 0x81, 0x00, 0x14, 0x02, 2, 3, 2, 'F','1','a','F','2','F','3','3','3' };
    const uint8_t b2[] = { 0x81, 0x00, 0x28, 0x04, 1, 'F','4','4','F','5','5' };
    append_ebml_elem(&c1, 0xA3U, b0, sizeof(b0));
    append_ebml_elem(&c1, 0xA3U, b1, sizeof(b1));
    append_ebml_elem(&c1, 0xA3U, b2, sizeof(b2));

    /* Cluster 2 (ts=2000ms): EBML lacing */
    append_ebml_uint(&c2, 0xE7U, 2000);
    const uint8_t b3[] = { 0x81, 0x00, 0x00, 0x06, 2, 0x84, 0xBD, 'F','6','6','6','F','7','F','8','8','8','8' };
    append_ebml_elem(&c2, 0xA3U, b3, sizeof(b3));

    append_ebml_elem(&seg, 0x1549A966U, info.data, info.len);
    append_ebml_elem(&seg, 0x1654AE6BU, tracks.data, tracks.len);
    append_ebml_elem(&seg, 0x1F43B675U, c1.data, c1.len);
    append_ebml_elem(&seg, 0x1F43B675U, c2.data, c2.len);

    sb_buf_append(&file, ebml.data, ebml.len);
    append_ebml_elem(&file, 0x18538067U, seg.data, seg.len);

    sb_track_err_t err;
    sb_source_t *src = sb_source_open_mem((const uint8_t *)file.data, file.len);
    sb_demux_t *d = sb_demux_open(src, &err);
    assert(d != NULL);
    const sb_stream_info_t *si = sb_demux_info(d);
    assert(si->codec == SB_CODEC_OPUS && si->opus_pre_skip == 312 && si->sample_rate == 48000);
    assert(fabs(si->duration_secs - 4.0) < 0.01);

    const char *exp[9] = { "F0", "F1a", "F2", "F333", "F44", "F55", "F666", "F7", "F8888" };
    sb_buf_t pkt;
    sb_buf_init(&pkt);
    for (int i = 0; i < 9; i++) {
        assert(sb_demux_next_packet(d, &pkt, &err) == 1);
        assert(strcmp(pkt.data, exp[i]) == 0);
    }
    assert(sb_demux_next_packet(d, &pkt, &err) == 0);

    /* Seek to 2.0s (no-cues linear scan) */
    double landed = 0.0;
    assert(sb_demux_seek(d, 2.0, &landed, &err));
    assert(fabs(landed - 2.0) < 0.05);
    assert(sb_demux_next_packet(d, &pkt, &err) == 1 && strcmp(pkt.data, "F666") == 0);

    sb_buf_free(&pkt);
    sb_demux_free(d);
    sb_buf_free(&ebml); sb_buf_free(&info); sb_buf_free(&tracks);
    sb_buf_free(&te); sb_buf_free(&audio); sb_buf_free(&c1);
    sb_buf_free(&c2); sb_buf_free(&seg); sb_buf_free(&file);
}

/* ---------- Loopback HTTP Range Source Test ---------- */

typedef struct {
    int lfd;
    uint16_t port;
    volatile int stop;
    uint8_t *payload;
    size_t plen;
} range_srv_t;

static void *range_srv_thread(void *arg) {
    range_srv_t *s = (range_srv_t *)arg;
    while (!s->stop) {
        int cfd = accept(s->lfd, NULL, NULL);
        if (cfd < 0) break;
        char buf[4096];
        for (;;) {
            ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) break;
            buf[n] = '\0';
            if (strncmp(buf, "GET /expired ", 13) == 0) {
                const char *r = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n";
                (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
                continue;
            }
            if (strncmp(buf, "GET /gone ", 10) == 0) {
                const char *r = "HTTP/1.1 410 Gone\r\nContent-Length: 0\r\n\r\n";
                (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
                continue;
            }
            size_t start = 0, end = s->plen - 1;
            const char *rh = strstr(buf, "Range: bytes=");
            if (rh) {
                unsigned long long a = 0, b = 0;
                if (sscanf(rh + 13, "%llu-%llu", &a, &b) == 2) {
                    start = (size_t)a;
                    end = (size_t)b;
                    if (end >= s->plen) end = s->plen - 1;
                }
            }
            if (start >= s->plen) {
                char r[128];
                snprintf(r, sizeof(r), "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%zu\r\nContent-Length: 0\r\n\r\n", s->plen);
                (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
                continue;
            }
            size_t slen = end - start + 1;
            char hdr[256];
            int hn = snprintf(hdr, sizeof(hdr),
                              "HTTP/1.1 206 Partial Content\r\n"
                              "Content-Range: bytes %zu-%zu/%zu\r\n"
                              "Content-Length: %zu\r\n\r\n",
                              start, end, s->plen, slen);
            (void)send(cfd, hdr, (size_t)hn, MSG_NOSIGNAL);
            size_t off = 0;
            while (off < slen) {
                ssize_t wn = send(cfd, s->payload + start + off, slen - off, MSG_NOSIGNAL);
                if (wn <= 0) break;
                off += (size_t)wn;
            }
        }
        close(cfd);
    }
    return NULL;
}

static void test_http_range_source(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1; setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin; memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET; sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(lfd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
    assert(listen(lfd, 8) == 0);
    socklen_t sl = sizeof(sin);
    assert(getsockname(lfd, (struct sockaddr *)&sin, &sl) == 0);

    size_t plen = 600000;
    uint8_t *payload = malloc(plen);
    for (size_t i = 0; i < plen; i++) payload[i] = (uint8_t)(i % 251);

    range_srv_t srv = { .lfd = lfd, .port = ntohs(sin.sin_port), .stop = 0, .payload = payload, .plen = plen };
    pthread_t th;
    assert(pthread_create(&th, NULL, range_srv_thread, &srv) == 0);

    sb_http_t *http = sb_http_new();
    sb_cancel_tok_t *cancel = sb_cancel_new();
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/track", (unsigned)srv.port);

    sb_track_err_t err;
    sb_source_t *src = sb_source_open_http(http, url, "SwampboxTest/1", cancel, &err);
    assert(src != NULL);

    uint8_t *got = malloc(plen);
    assert(sb_source_read_exact(src, got, plen, &err));
    assert(memcmp(got, payload, plen) == 0);
    free(got);

    /* Backward seek + SEEK_END */
    assert(sb_source_seek(src, 300000, &err));
    uint8_t mid[64];
    assert(sb_source_read_exact(src, mid, 64, &err));
    assert(memcmp(mid, payload + 300000, 64) == 0);

    uint64_t endp = 0;
    assert(sb_source_seek_end(src, -32, &endp, &err) && endp == plen - 32);
    uint8_t tail[32];
    assert(sb_source_read_exact(src, tail, 32, &err));
    assert(memcmp(tail, payload + plen - 32, 32) == 0);
    assert(sb_source_read(src, tail, 8, &err) == 0);
    sb_source_close(src);

    /* 403 / 410 -> SB_TRACK_EXPIRED */
    const char *exps[2] = { "/expired", "/gone" };
    for (int i = 0; i < 2; i++) {
        snprintf(url, sizeof(url), "http://127.0.0.1:%u%s", (unsigned)srv.port, exps[i]);
        assert(sb_source_open_http(http, url, "SwampboxTest/1", cancel, &err) == NULL);
        assert(err.kind == SB_TRACK_EXPIRED);
    }

    sb_cancel_unref(cancel);
    sb_http_free(http);
    srv.stop = 1;
    shutdown(lfd, SHUT_RDWR);
    close(lfd);
    pthread_join(th, NULL);
    free(payload);
}

static void verify_real_cached_tracks(void) {
    const char *home = getenv("HOME");
    if (!home) return;
    char dir_path[512];
    snprintf(dir_path, sizeof(dir_path), "%s/.cache/ogremagi.swampbox/offline/tracks", home);
    DIR *d = opendir(dir_path);
    if (!d) return;

    sb_http_t *http = sb_http_new();
    int tested = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && tested < 3) {
        if (de->d_name[0] == '.') continue;
        size_t n = strlen(de->d_name);
        if (n < 5) continue;
        if (strcmp(de->d_name + n - 5, ".webm") != 0 && strcmp(de->d_name + n - 4, ".m4a") != 0) continue;

        char url[1024];
        snprintf(url, sizeof(url), "file://%s/%s", dir_path, de->d_name);
        sb_cancel_tok_t *c = sb_cancel_new();
        sb_track_err_t err;
        sb_active_track_t *tr = sb_track_open(http, url, "", c, 0.0, &err);
        assert(tr != NULL);
        assert(sb_track_sample_rate(tr) == 48000);
        assert(sb_track_duration(tr) > 10.0);

        float max_abs = 0.0f;
        for (int p = 0; p < 50; p++) {
            assert(sb_track_ensure_pcm(tr, false, false, &err) == 1);
            size_t n_samp = 0;
            const float *pcm = sb_track_pending(tr, &n_samp);
            assert(n_samp > 0);
            for (size_t i = 0; i < n_samp; i++) {
                assert(isfinite(pcm[i]));
                if (fabsf(pcm[i]) > max_abs) max_abs = fabsf(pcm[i]);
            }
            sb_track_consume_pending(tr, n_samp);
        }
        assert(max_abs > 0.005f);

        /* Seek to 30s and back to 0s */
        double actual = 0.0;
        assert(sb_track_seek(tr, 30.0, &actual, &err));
        assert(fabs(actual - 30.0) < 0.5);
        assert(sb_track_ensure_pcm(tr, false, false, &err) == 1);
        assert(sb_track_seek(tr, 0.0, &actual, &err));
        assert(actual < 0.5);

        sb_track_close(tr);
        sb_cancel_unref(c);
        tested++;
    }
    closedir(d);
    sb_http_free(http);
    if (tested > 0) {
        printf("  decoded & sought %d real cached offline track(s) (WebM/MP4)\n", tested);
    }
}

static void test_player_lifecycle(void) {
    sb_http_t *http = sb_http_new();
    sb_err_t err;
    sb_player_t *p = sb_player_spawn(http, NULL, NULL, &err);
    assert(p != NULL);
    assert(sb_player_set_volume(p, 75));
    assert(sb_player_set_crossfade(p, 4));
    assert(sb_player_set_trim_silence(p, true));
    assert(sb_player_stop(p));
    usleep(50000);
    sb_player_event_t ev;
    assert(sb_player_pop_event(p, &ev));
    assert(ev.kind == SB_PEV_STATE && !ev.playing);
    sb_player_shutdown(p);
    sb_http_free(http);
}

int main(void) {
    test_ring();
    test_dsp_and_crossfade();
    test_visualizer();
    test_resampler();
    test_demux_webm_synthetic();
    test_http_range_source();
    verify_real_cached_tracks();
    test_player_lifecycle();
    printf("test_phase4: ALL PASSED\n");
    return 0;
}
