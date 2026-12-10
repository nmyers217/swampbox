#include "audio/decode.h"

#include "audio/dsp.h"
#include "core/log.h"
#include "glint_aac.h"
#include "opus.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OPUS_MAX_FRAME_SAMPLES 5760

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
    OpusDecoder *opus_dec;
    size_t opus_pre_skip_rem;

    /* Static MIT glint AAC-LC state */
    glint_aac_dec_t *aac_dec;
    int aac_sr_index;
    int aac_channels;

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
    int frames = opus_decode_float(t->opus_dec, pkt, (opus_int32)pkt_len, *out_buf,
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
    if (pkt_len == 0 || !t->aac_dec) return true;
    if (!ensure_f32_cap(out_buf, out_cap, 2048)) return false;

    int frames = glint_aac_decode_raw(t->aac_dec, pkt, pkt_len,
                                      t->aac_sr_index, t->aac_channels, *out_buf);
    if (frames <= 0) {
        SB_DEBUG("audio", "skipping corrupt AAC frame: %d", frames);
        return true;
    }
    *out_len = (size_t)frames * 2U;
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
        int oerr = 0;
        t->opus_dec = opus_decoder_create(48000, 2, &oerr);
        if (!t->opus_dec || oerr != OPUS_OK) {
            sb_track_err_set(err, SB_TRACK_FAILED, "opus_decoder_create failed: %d", oerr);
            sb_track_close(t);
            return NULL;
        }
        t->opus_pre_skip_rem = info->opus_pre_skip;
    } else {
        t->aac_dec = glint_aac_new();
        if (!t->aac_dec) {
            sb_track_err_set(err, SB_TRACK_FAILED, "glint_aac_new failed");
            sb_track_close(t);
            return NULL;
        }
        int sr_idx = glint_aac_sr_index(info->sample_rate);
        if (sr_idx < 0 && info->aac_asc_len >= 2) {
            sr_idx = (int)(((info->aac_asc[0] & 0x07U) << 1) | ((info->aac_asc[1] >> 7) & 0x01U));
        }
        if (sr_idx < 0 || sr_idx >= 12) sr_idx = 4; /* 44100 Hz fallback */
        int ch = 2;
        if (info->aac_asc_len >= 2) {
            int cfg = (int)((info->aac_asc[1] >> 3) & 0x0FU);
            if (cfg == 1 || cfg == 2) ch = cfg;
        }
        t->aac_sr_index = sr_idx;
        t->aac_channels = ch;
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
    if (t->opus_dec) opus_decoder_destroy(t->opus_dec);
    if (t->aac_dec) glint_aac_free(t->aac_dec);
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
        OpusDecoder *fresh = opus_decoder_create(48000, 2, &oerr);
        if (fresh && oerr == OPUS_OK) {
            if (t->opus_dec) opus_decoder_destroy(t->opus_dec);
            t->opus_dec = fresh;
        }
    } else {
        glint_aac_reset(t->aac_dec);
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
