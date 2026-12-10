#include "audio/decode.h"

#include "audio/dsp.h"
#include "core/log.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OPUS_MAX_FRAME_SAMPLES 5760
#define AAC_PCM_BUF_SAMPLES    (4096 * 8)

/* ---------- Lazy dlopen("libopus.so.0") ---------- */

typedef void *(*fn_opus_create_t)(int fs, int channels, int *error);
typedef int   (*fn_opus_decode_f_t)(void *st, const unsigned char *data, int len,
                                    float *pcm, int frame_size, int decode_fec);
typedef void  (*fn_opus_destroy_t)(void *st);

typedef struct {
    bool loaded;
    bool ok;
    fn_opus_create_t create;
    fn_opus_decode_f_t decode_float;
    fn_opus_destroy_t destroy;
    char err[128];
} opus_api_t;

static pthread_mutex_t g_opus_mu = PTHREAD_MUTEX_INITIALIZER;
static opus_api_t g_opus;

static bool load_opus_api(sb_track_err_t *err) {
    pthread_mutex_lock(&g_opus_mu);
    if (!g_opus.loaded) {
        g_opus.loaded = true;
        void *h = dlopen("libopus.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!h) h = dlopen("libopus.so", RTLD_LAZY | RTLD_LOCAL);
        if (!h) {
            snprintf(g_opus.err, sizeof(g_opus.err), "libopus.so.0 not found");
        } else {
            union { void *p; fn_opus_create_t f; } u1;
            union { void *p; fn_opus_decode_f_t f; } u2;
            union { void *p; fn_opus_destroy_t f; } u3;
            u1.p = dlsym(h, "opus_decoder_create");
            u2.p = dlsym(h, "opus_decode_float");
            u3.p = dlsym(h, "opus_decoder_destroy");
            if (u1.p && u2.p && u3.p) {
                g_opus.create = u1.f;
                g_opus.decode_float = u2.f;
                g_opus.destroy = u3.f;
                g_opus.ok = true;
            } else {
                snprintf(g_opus.err, sizeof(g_opus.err), "missing libopus symbols");
            }
        }
    }
    bool ok = g_opus.ok;
    if (!ok) sb_track_err_set(err, SB_TRACK_FAILED, "%s", g_opus.err);
    pthread_mutex_unlock(&g_opus_mu);
    return ok;
}

/* ---------- Lazy dlopen("libfdk-aac.so.2") ---------- */

#define TT_MP4_RAW              0
#define AAC_DEC_OK              0
#define AAC_DEC_NOT_ENOUGH_BITS 0x1002
#define AACDEC_CLRHIST          8U

typedef struct {
    int sample_rate;
    int frame_size;
    int num_channels;
} fdk_stream_info_head_t;

typedef void *(*fn_aac_open_t)(int transport_fmt, unsigned nr_layers);
typedef int   (*fn_aac_cfg_t)(void *h, unsigned char **conf, const unsigned *len);
typedef int   (*fn_aac_fill_t)(void *h, unsigned char **pbuf, const unsigned *bsz, unsigned *valid);
typedef int   (*fn_aac_dec_t)(void *h, int16_t *pcm, int pcm_len, unsigned flags);
typedef const fdk_stream_info_head_t *(*fn_aac_info_t)(void *h);
typedef void  (*fn_aac_close_t)(void *h);

typedef struct {
    bool loaded;
    bool ok;
    fn_aac_open_t open;
    fn_aac_cfg_t config_raw;
    fn_aac_fill_t fill;
    fn_aac_dec_t decode_frame;
    fn_aac_info_t get_stream_info;
    fn_aac_close_t close;
    char err[128];
} fdk_api_t;

static pthread_mutex_t g_fdk_mu = PTHREAD_MUTEX_INITIALIZER;
static fdk_api_t g_fdk;

static bool load_fdk_api(sb_track_err_t *err) {
    pthread_mutex_lock(&g_fdk_mu);
    if (!g_fdk.loaded) {
        g_fdk.loaded = true;
        void *h = dlopen("libfdk-aac.so.2", RTLD_LAZY | RTLD_LOCAL);
        if (!h) h = dlopen("libfdk-aac.so", RTLD_LAZY | RTLD_LOCAL);
        if (!h) {
            snprintf(g_fdk.err, sizeof(g_fdk.err),
                     "libfdk-aac.so.2 not found (install libfdk-aac for AAC streams)");
        } else {
            union { void *p; fn_aac_open_t f; } u1;
            union { void *p; fn_aac_cfg_t f; } u2;
            union { void *p; fn_aac_fill_t f; } u3;
            union { void *p; fn_aac_dec_t f; } u4;
            union { void *p; fn_aac_info_t f; } u5;
            union { void *p; fn_aac_close_t f; } u6;
            u1.p = dlsym(h, "aacDecoder_Open");
            u2.p = dlsym(h, "aacDecoder_ConfigRaw");
            u3.p = dlsym(h, "aacDecoder_Fill");
            u4.p = dlsym(h, "aacDecoder_DecodeFrame");
            u5.p = dlsym(h, "aacDecoder_GetStreamInfo");
            u6.p = dlsym(h, "aacDecoder_Close");
            if (u1.p && u2.p && u3.p && u4.p && u5.p && u6.p) {
                g_fdk.open = u1.f;
                g_fdk.config_raw = u2.f;
                g_fdk.fill = u3.f;
                g_fdk.decode_frame = u4.f;
                g_fdk.get_stream_info = u5.f;
                g_fdk.close = u6.f;
                g_fdk.ok = true;
            } else {
                snprintf(g_fdk.err, sizeof(g_fdk.err), "missing libfdk-aac symbols");
            }
        }
    }
    bool ok = g_fdk.ok;
    if (!ok) sb_track_err_set(err, SB_TRACK_FAILED, "%s", g_fdk.err);
    pthread_mutex_unlock(&g_fdk_mu);
    return ok;
}

/* ---------- 4-point Catmull-Rom Stereo Resampler ---------- */

bool sb_resampler_init(sb_resampler_t *rs, uint32_t in_rate) {
    memset(rs, 0, sizeof(*rs));
    rs->step = (double)(in_rate > 0 ? in_rate : 1) / (double)SB_OUTPUT_SAMPLE_RATE;
    rs->pos = 1.0;
    rs->hist_cap = 4096;
    rs->hist = calloc(rs->hist_cap, sizeof(float));
    if (!rs->hist) return false;
    rs->hist_len = 6; /* 3 stereo frames of zero history */
    return true;
}

void sb_resampler_reset(sb_resampler_t *rs) {
    if (!rs || !rs->hist) return;
    rs->pos = 1.0;
    rs->hist_len = 6;
    memset(rs->hist, 0, 6 * sizeof(float));
}

void sb_resampler_free(sb_resampler_t *rs) {
    if (!rs) return;
    free(rs->hist);
    free(rs->scratch);
    memset(rs, 0, sizeof(*rs));
}

static bool ensure_f32_cap(float **buf, size_t *cap, size_t need) {
    if (*cap >= need) return true;
    size_t nc = *cap ? *cap * 2 : 4096;
    while (nc < need) nc *= 2;
    float *p = realloc(*buf, nc * sizeof(float));
    if (!p) return false;
    *buf = p;
    *cap = nc;
    return true;
}

bool sb_resampler_process(sb_resampler_t *rs, const float *in_pcm, size_t in_samples,
                          float **out_buf, size_t *out_len, size_t *out_cap) {
    *out_len = 0;
    if (!rs || in_samples < 2) return true;

    if (!ensure_f32_cap(&rs->hist, &rs->hist_cap, rs->hist_len + in_samples)) return false;
    memcpy(rs->hist + rs->hist_len, in_pcm, in_samples * sizeof(float));
    rs->hist_len += in_samples;

    size_t frames = rs->hist_len / 2;
    if (frames < 4) return true;

    double max_pos = (double)(frames - 2);
    size_t est = (max_pos > rs->pos) ? ((size_t)((max_pos - rs->pos) / rs->step) + 8) : 8;
    if (!ensure_f32_cap(out_buf, out_cap, est * 2)) return false;

    size_t o = 0;
    while (rs->pos < max_pos) {
        if (o + 2 > *out_cap) {
            if (!ensure_f32_cap(out_buf, out_cap, o + 256)) return false;
        }
        size_t idx = (size_t)rs->pos;
        float t = (float)(rs->pos - (double)idx);
        size_t i0 = (idx - 1) * 2;
        size_t i1 = idx * 2;
        size_t i2 = (idx + 1) * 2;
        size_t i3 = (idx + 2) * 2;
        for (size_t ch = 0; ch < 2; ch++) {
            float y0 = rs->hist[i0 + ch];
            float y1 = rs->hist[i1 + ch];
            float y2 = rs->hist[i2 + ch];
            float y3 = rs->hist[i3 + ch];
            float c0 = y1;
            float c1 = 0.5f * (y2 - y0);
            float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
            (*out_buf)[o++] = ((c3 * t + c2) * t + c1) * t + c0;
        }
        rs->pos += rs->step;
    }

    size_t consume = (rs->pos >= 1.0) ? ((size_t)rs->pos - 1) : 0;
    if (consume > frames - 3) consume = frames - 3;
    if (consume > 0) {
        size_t rem_samples = rs->hist_len - consume * 2;
        memmove(rs->hist, rs->hist + consume * 2, rem_samples * sizeof(float));
        rs->hist_len = rem_samples;
        rs->pos -= (double)consume;
    }

    *out_len = o;
    return true;
}

/* ---------- ActiveTrack ---------- */

struct sb_active_track {
    sb_demux_t *demux;
    sb_codec_kind_t codec;

    /* Opus state */
    void *opus_dec;
    size_t opus_pre_skip_rem;

    /* FDK-AAC state */
    void *fdk_dec;
    int16_t *fdk_i16;
    bool fdk_clear_next;

    bool has_resampler;
    sb_resampler_t resampler;

    uint32_t sample_rate;
    double duration_secs;
    double seek_base_secs;
    uint64_t decoded_frames;

    bool leading_trimmed;
    uint64_t leading_skipped_frames;
    size_t fade_in_offset;
    size_t fade_in_total;
    uint64_t trailing_silent_frames;

    bool decoder_eof;
    bool ended_emitted;

    sb_buf_t pkt_buf;
    float *pending_pcm;
    size_t pending_len;
    size_t pending_cap;
    size_t pending_offset;
};

static bool decode_opus_pkt(sb_active_track_t *t, const uint8_t *pkt, size_t pkt_len,
                            float **out_buf, size_t *out_len, size_t *out_cap, sb_track_err_t *err) {
    *out_len = 0;
    if (!ensure_f32_cap(out_buf, out_cap, OPUS_MAX_FRAME_SAMPLES * 2)) return false;
    int frames = g_opus.decode_float(t->opus_dec, pkt, (int)pkt_len, *out_buf,
                                     OPUS_MAX_FRAME_SAMPLES, 0);
    if (frames < 0) {
        sb_track_err_set(err, SB_TRACK_FAILED, "opus_decode_float error: %d", frames);
        return false;
    }
    size_t nframes = (size_t)frames;
    size_t nsamples = nframes * 2;
    if (t->opus_pre_skip_rem > 0) {
        size_t skip = t->opus_pre_skip_rem < nframes ? t->opus_pre_skip_rem : nframes;
        t->opus_pre_skip_rem -= skip;
        if (skip > 0) {
            nsamples -= skip * 2;
            if (nsamples > 0) memmove(*out_buf, *out_buf + skip * 2, nsamples * sizeof(float));
        }
    }
    *out_len = nsamples;
    return true;
}

static bool decode_aac_pkt(sb_active_track_t *t, const uint8_t *pkt, size_t pkt_len,
                           float **out_buf, size_t *out_len, size_t *out_cap) {
    *out_len = 0;
    if (pkt_len == 0) return true;
    unsigned char *ptr = (unsigned char *)pkt;
    unsigned bsz = (unsigned)pkt_len;
    unsigned valid = bsz;
    int ferr = g_fdk.fill(t->fdk_dec, &ptr, &bsz, &valid);
    if (ferr != AAC_DEC_OK) {
        SB_DEBUG("audio", "aacDecoder_Fill error: 0x%x", (unsigned)ferr);
        return true;
    }
    unsigned flags = t->fdk_clear_next ? AACDEC_CLRHIST : 0U;
    t->fdk_clear_next = false;
    int derr = g_fdk.decode_frame(t->fdk_dec, t->fdk_i16, AAC_PCM_BUF_SAMPLES, flags);
    if (derr == AAC_DEC_NOT_ENOUGH_BITS) return true;
    if (derr != AAC_DEC_OK) {
        SB_DEBUG("audio", "skipping corrupt AAC frame: 0x%x", (unsigned)derr);
        return true;
    }
    const fdk_stream_info_head_t *si = g_fdk.get_stream_info(t->fdk_dec);
    if (!si || si->frame_size <= 0 || si->num_channels <= 0) return true;
    size_t fsz = (size_t)si->frame_size;
    size_t ch = (size_t)si->num_channels;
    if (fsz * ch > AAC_PCM_BUF_SAMPLES) return true;
    if (!ensure_f32_cap(out_buf, out_cap, fsz * 2)) return false;

    const float scale = 1.0f / 32768.0f;
    float *dst = *out_buf;
    if (ch == 2) {
        for (size_t i = 0; i < fsz * 2; i++) dst[i] = (float)t->fdk_i16[i] * scale;
    } else if (ch == 1) {
        for (size_t i = 0; i < fsz; i++) {
            float v = (float)t->fdk_i16[i] * scale;
            dst[i * 2] = v;
            dst[i * 2 + 1] = v;
        }
    } else {
        for (size_t i = 0; i < fsz; i++) {
            dst[i * 2] = (float)t->fdk_i16[i * ch] * scale;
            dst[i * 2 + 1] = (float)t->fdk_i16[i * ch + 1] * scale;
        }
    }
    *out_len = fsz * 2;
    return true;
}

sb_active_track_t *sb_track_open(sb_http_t *http, const char *url, const char *user_agent,
                                 sb_cancel_tok_t *cancel, double seek_secs, sb_track_err_t *err) {
    sb_source_t *src = NULL;
    if (url && strncmp(url, "file://", 7) == 0) {
        src = sb_source_open_file(url + 7, err);
    } else {
        src = sb_source_open_http(http, url, user_agent, cancel, err);
    }
    if (!src) return NULL;

    sb_demux_t *demux = sb_demux_open(src, err);
    if (!demux) return NULL;

    const sb_stream_info_t *info = sb_demux_info(demux);
    sb_active_track_t *t = calloc(1, sizeof(*t));
    if (!t) {
        sb_demux_free(demux);
        return NULL;
    }
    t->demux = demux;
    t->codec = info->codec;
    t->sample_rate = SB_OUTPUT_SAMPLE_RATE;
    t->duration_secs = info->duration_secs;
    t->leading_trimmed = (seek_secs > 0.25);
    sb_buf_init(&t->pkt_buf);

    if (info->codec == SB_CODEC_OPUS) {
        if (!load_opus_api(err)) { sb_track_close(t); return NULL; }
        int oerr = 0;
        t->opus_dec = g_opus.create(48000, 2, &oerr);
        if (!t->opus_dec || oerr != 0) {
            sb_track_err_set(err, SB_TRACK_FAILED, "opus_decoder_create failed: %d", oerr);
            sb_track_close(t);
            return NULL;
        }
        t->opus_pre_skip_rem = info->opus_pre_skip;
    } else {
        if (!load_fdk_api(err)) { sb_track_close(t); return NULL; }
        t->fdk_dec = g_fdk.open(TT_MP4_RAW, 1);
        if (!t->fdk_dec) {
            sb_track_err_set(err, SB_TRACK_FAILED, "aacDecoder_Open failed");
            sb_track_close(t);
            return NULL;
        }
        if (info->aac_asc_len > 0) {
            unsigned char *p = (unsigned char *)info->aac_asc;
            unsigned l = (unsigned)info->aac_asc_len;
            int cerr = g_fdk.config_raw(t->fdk_dec, &p, &l);
            if (cerr != AAC_DEC_OK) {
                sb_track_err_set(err, SB_TRACK_FAILED, "aacDecoder_ConfigRaw failed: 0x%x", (unsigned)cerr);
                sb_track_close(t);
                return NULL;
            }
        }
        t->fdk_i16 = calloc(AAC_PCM_BUF_SAMPLES, sizeof(int16_t));
        if (!t->fdk_i16) { sb_track_close(t); return NULL; }
    }

    if (info->sample_rate != SB_OUTPUT_SAMPLE_RATE) {
        if (!sb_resampler_init(&t->resampler, info->sample_rate)) {
            sb_track_close(t);
            return NULL;
        }
        t->has_resampler = true;
    }

    if (seek_secs > 0.25) {
        sb_track_err_t serr;
        sb_track_err_clear(&serr);
        if (!sb_track_seek(t, seek_secs, NULL, &serr) && serr.kind == SB_TRACK_EXPIRED) {
            if (err) *err = serr;
            sb_track_close(t);
            return NULL;
        }
    }
    return t;
}

void sb_track_close(sb_active_track_t *t) {
    if (!t) return;
    if (t->opus_dec && g_opus.ok) g_opus.destroy(t->opus_dec);
    if (t->fdk_dec && g_fdk.ok) g_fdk.close(t->fdk_dec);
    free(t->fdk_i16);
    if (t->has_resampler) sb_resampler_free(&t->resampler);
    sb_buf_free(&t->pkt_buf);
    free(t->pending_pcm);
    sb_demux_free(t->demux);
    free(t);
}

uint32_t sb_track_sample_rate(const sb_active_track_t *t) { return t ? t->sample_rate : SB_OUTPUT_SAMPLE_RATE; }
double sb_track_duration(const sb_active_track_t *t) { return t ? t->duration_secs : 0.0; }
double sb_track_seek_base(const sb_active_track_t *t) { return t ? t->seek_base_secs : 0.0; }
void sb_track_set_seek_base(sb_active_track_t *t, double secs) { if (t) t->seek_base_secs = secs; }
double sb_track_decoded_pos(const sb_active_track_t *t) {
    return t ? (t->seek_base_secs + (double)t->decoded_frames / (double)t->sample_rate) : 0.0;
}
bool sb_track_eof(const sb_active_track_t *t) { return !t || t->decoder_eof; }
void sb_track_set_eof(sb_active_track_t *t, bool eof) { if (t) t->decoder_eof = eof; }
bool sb_track_ended_emitted(const sb_active_track_t *t) { return t && t->ended_emitted; }
void sb_track_set_ended_emitted(sb_active_track_t *t, bool em) { if (t) t->ended_emitted = em; }

const float *sb_track_pending(const sb_active_track_t *t, size_t *out_samples) {
    if (!t || t->pending_offset >= t->pending_len) {
        *out_samples = 0;
        return NULL;
    }
    *out_samples = t->pending_len - t->pending_offset;
    return t->pending_pcm + t->pending_offset;
}

void sb_track_consume_pending(sb_active_track_t *t, size_t samples) {
    if (!t) return;
    t->pending_offset += samples;
    if (t->pending_offset > t->pending_len) t->pending_offset = t->pending_len;
    t->decoded_frames += (uint64_t)(samples / 2);
}

bool sb_track_seek(sb_active_track_t *t, double secs, double *out_actual, sb_track_err_t *err) {
    if (!t) return false;
    double clamped = secs < 0.0 ? 0.0 : secs;
    if (t->duration_secs > 0.0 && clamped > t->duration_secs) clamped = t->duration_secs;

    double actual = 0.0;
    if (!sb_demux_seek(t->demux, clamped, &actual, err)) return false;

    if (t->codec == SB_CODEC_OPUS) {
        t->opus_pre_skip_rem = 0;
        int oerr = 0;
        void *fresh = g_opus.create(48000, 2, &oerr);
        if (fresh && oerr == 0) {
            if (t->opus_dec) g_opus.destroy(t->opus_dec);
            t->opus_dec = fresh;
        }
    } else {
        t->fdk_clear_next = true;
    }
    if (t->has_resampler) sb_resampler_reset(&t->resampler);

    t->pending_len = 0;
    t->pending_offset = 0;
    t->decoded_frames = 0;
    t->leading_trimmed = true;
    t->leading_skipped_frames = 0;
    t->fade_in_offset = 0;
    t->fade_in_total = 0;
    t->trailing_silent_frames = 0;
    t->decoder_eof = false;
    t->ended_emitted = false;
    t->seek_base_secs = actual;
    if (out_actual) *out_actual = actual;
    return true;
}

static void apply_silence_trim(sb_active_track_t *t, bool trim_enabled, bool allow_trailing) {
    if (!trim_enabled) {
        t->leading_trimmed = true;
        t->trailing_silent_frames = 0;
        return;
    }
    if (t->pending_offset >= t->pending_len) return;

    if (!t->leading_trimmed) {
        uint64_t max_skip = (uint64_t)t->sample_rate * 15ULL;
        bool apply_fade = false;
        size_t rem = t->pending_len - t->pending_offset;
        size_t first = sb_find_first_non_silent_frame(t->pending_pcm + t->pending_offset,
                                                      rem, SB_SILENCE_THRESHOLD);
        if (first == SIZE_MAX) {
            uint64_t pkt_frames = (uint64_t)(rem / 2);
            if (t->leading_skipped_frames + pkt_frames <= max_skip) {
                t->leading_skipped_frames += pkt_frames;
                t->pending_offset = t->pending_len;
                return;
            }
            t->leading_trimmed = true;
        } else {
            t->leading_skipped_frames += (uint64_t)first;
            t->pending_offset += first * 2;
            t->leading_trimmed = true;
            apply_fade = true;
        }
        if (t->leading_skipped_frames > 0) {
            t->seek_base_secs += (double)t->leading_skipped_frames / (double)t->sample_rate;
            if (apply_fade) {
                t->fade_in_total = (t->sample_rate / 200U) > 0 ? (t->sample_rate / 200U) : 1;
                t->fade_in_offset = 0;
            }
        }
    }

    if (t->fade_in_offset < t->fade_in_total && t->pending_offset < t->pending_len) {
        size_t rem = t->pending_len - t->pending_offset;
        sb_apply_fade_in(t->pending_pcm + t->pending_offset, rem,
                         t->fade_in_offset, t->fade_in_total);
        t->fade_in_offset += rem / 2;
    }

    if (allow_trailing && t->leading_trimmed && t->duration_secs > 10.0 &&
        t->pending_offset < t->pending_len) {
        double pos = sb_track_decoded_pos(t);
        if (pos >= t->duration_secs - 15.0) {
            size_t rem = t->pending_len - t->pending_offset;
            t->trailing_silent_frames = sb_update_trailing_silence(
                t->pending_pcm + t->pending_offset, rem,
                SB_SILENCE_THRESHOLD, t->trailing_silent_frames);
            uint64_t trigger = ((uint64_t)t->sample_rate * 2ULL) / 5ULL;
            if (t->trailing_silent_frames >= trigger) {
                SB_DEBUG("audio", "trimming trailing silence at %.2fs / %.2fs", pos, t->duration_secs);
                t->decoder_eof = true;
                t->pending_offset = t->pending_len;
            }
        } else {
            t->trailing_silent_frames = 0;
        }
    }
}

static int decode_next_packet(sb_active_track_t *t, sb_track_err_t *err) {
    for (;;) {
        int r = sb_demux_next_packet(t->demux, &t->pkt_buf, err);
        if (r < 0) return -1;
        if (r == 0) {
            t->decoder_eof = true;
            return 0;
        }

        size_t produced = 0;
        if (t->has_resampler) {
            size_t raw_len = 0;
            bool ok = (t->codec == SB_CODEC_OPUS)
                          ? decode_opus_pkt(t, (const uint8_t *)t->pkt_buf.data, t->pkt_buf.len,
                                            &t->resampler.scratch, &raw_len, &t->resampler.scratch_cap, err)
                          : decode_aac_pkt(t, (const uint8_t *)t->pkt_buf.data, t->pkt_buf.len,
                                           &t->resampler.scratch, &raw_len, &t->resampler.scratch_cap);
            if (!ok) return -1;
            if (raw_len > 0) {
                if (!sb_resampler_process(&t->resampler, t->resampler.scratch, raw_len,
                                          &t->pending_pcm, &produced, &t->pending_cap)) {
                    return -1;
                }
            }
        } else {
            bool ok = (t->codec == SB_CODEC_OPUS)
                          ? decode_opus_pkt(t, (const uint8_t *)t->pkt_buf.data, t->pkt_buf.len,
                                            &t->pending_pcm, &produced, &t->pending_cap, err)
                          : decode_aac_pkt(t, (const uint8_t *)t->pkt_buf.data, t->pkt_buf.len,
                                           &t->pending_pcm, &produced, &t->pending_cap);
            if (!ok) return -1;
        }

        if (produced > 0) {
            t->pending_len = produced;
            t->pending_offset = 0;
            return 1;
        }
    }
}

int sb_track_ensure_pcm(sb_active_track_t *t, bool trim_silence, bool allow_trailing_trim,
                        sb_track_err_t *err) {
    while (t->pending_offset >= t->pending_len) {
        if (t->decoder_eof) return 0;
        int r = decode_next_packet(t, err);
        if (r <= 0) return r;
        apply_silence_trim(t, trim_silence, allow_trailing_trim);
    }
    return 1;
}
