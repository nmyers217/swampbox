#include "audio/dsp.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const double EQ_FREQS[10] = {
    32.0, 64.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0
};

static sb_biquad_coeffs_t biquad_identity(void) {
    sb_biquad_coeffs_t c = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    return c;
}

static sb_biquad_coeffs_t biquad_from_raw(double b0, double b1, double b2,
                                          double a0, double a1, double a2) {
    sb_biquad_coeffs_t c;
    c.b0 = (float)(b0 / a0);
    c.b1 = (float)(b1 / a0);
    c.b2 = (float)(b2 / a0);
    c.a1 = (float)(a1 / a0);
    c.a2 = (float)(a2 / a0);
    return c;
}

static sb_biquad_coeffs_t biquad_shelf(double freq, double sr, double gain_db, bool high) {
    double a = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * freq / sr;
    double s = high ? 1.0 : -1.0;
    double sc = s * cos(w0);
    double two_sqrt_a_alpha = 2.0 * sqrt(a) * (sin(w0) / 2.0 * sqrt(2.0));

    return biquad_from_raw(
        a * ((a + 1.0) + (a - 1.0) * sc + two_sqrt_a_alpha),
        -2.0 * s * a * ((a - 1.0) + (a + 1.0) * sc),
        a * ((a + 1.0) + (a - 1.0) * sc - two_sqrt_a_alpha),
        (a + 1.0) - (a - 1.0) * sc + two_sqrt_a_alpha,
        2.0 * s * ((a - 1.0) - (a + 1.0) * sc),
        (a + 1.0) - (a - 1.0) * sc - two_sqrt_a_alpha
    );
}

static sb_biquad_coeffs_t biquad_peaking(double freq, double sr, double gain_db, double q) {
    double a = pow(10.0, gain_db / 40.0);
    double w0 = 2.0 * M_PI * freq / sr;
    double cos_w0 = cos(w0);
    double alpha = sin(w0) / (2.0 * q);

    return biquad_from_raw(
        1.0 + alpha * a,
        -2.0 * cos_w0,
        1.0 - alpha * a,
        1.0 + alpha / a,
        -2.0 * cos_w0,
        1.0 - alpha / a
    );
}

static double clamp_d(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float clamp_f(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

float sb_loudness_norm_gain(bool has_db, double loudness_db, bool enabled) {
    if (!enabled || !has_db || !isfinite(loudness_db) || loudness_db <= 0.0) {
        return 1.0f;
    }
    double db = loudness_db > 24.0 ? 24.0 : loudness_db;
    return (float)pow(10.0, -db / 20.0);
}

void sb_dsp_params_build(sb_dsp_params_t *out, const sb_eq_config_t *eq,
                         uint8_t volume, bool muted,
                         bool has_loudness_db, double track_loudness_db,
                         bool normalize_loudness, uint32_t sample_rate) {
    memset(out, 0, sizeof(*out));
    double sr = (double)(sample_rate > 8000 ? sample_rate : 8000);
    for (int i = 0; i < 10; i++) out->bands[i] = biquad_identity();

    if (eq && eq->enabled) {
        out->eq_enabled = true;
        for (int i = 0; i < 10; i++) {
            double g = clamp_d(eq->bands[i], -12.0, 12.0);
            if (fabs(g) >= 0.05 && EQ_FREQS[i] < sr * 0.48) {
                if (i == 0) out->bands[i] = biquad_shelf(EQ_FREQS[i], sr, g, false);
                else if (i == 9) out->bands[i] = biquad_shelf(EQ_FREQS[i], sr, g, true);
                else out->bands[i] = biquad_peaking(EQ_FREQS[i], sr, g, 1.0);
                out->band_active[i] = true;
            }
        }
    }

    if (eq && eq->enabled && fabs(eq->preamp) >= 0.05) {
        out->preamp_gain = (float)pow(10.0, clamp_d(eq->preamp, -12.0, 12.0) / 20.0);
    } else {
        out->preamp_gain = 1.0f;
    }

    float norm_gain = sb_loudness_norm_gain(has_loudness_db, track_loudness_db, normalize_loudness);
    if (muted) {
        out->target_gain = 0.0f;
    } else {
        float v = (float)(volume > 100 ? 100 : volume) / 100.0f;
        out->target_gain = v * v * norm_gain;
    }
    out->loudness = (eq && eq->enabled && eq->loudness);
}

void sb_rt_dsp_init(sb_rt_dsp_t *rt, const sb_dsp_params_t *params, uint64_t version) {
    memset(rt, 0, sizeof(*rt));
    rt->params = *params;
    rt->seen_version = version;
    rt->cur_gain = params->target_gain;
    rt->rms_sq = 0.04f;
    rt->loudness_gain = 1.0f;
}

static inline float soft_clip(float x) {
    if (x > 0.85f) return 0.85f + 0.14f * tanhf((x - 0.85f) / 0.14f);
    if (x < -0.85f) return -0.85f + 0.14f * tanhf((x + 0.85f) / 0.14f);
    return x;
}

void sb_rt_dsp_process_interleaved(sb_rt_dsp_t *rt, float *buf, size_t sample_count) {
    const sb_dsp_params_t p = rt->params;
    size_t frames = sample_count / 2;
    for (size_t f = 0; f < frames; f++) {
        float l = buf[f * 2];
        float r = buf[f * 2 + 1];

        if (p.eq_enabled) {
            l *= p.preamp_gain;
            r *= p.preamp_gain;
            for (int i = 0; i < 10; i++) {
                if (p.band_active[i]) {
                    const sb_biquad_coeffs_t *c = &p.bands[i];
                    sb_biquad_state_t *s = &rt->states[i];
                    float yl = c->b0 * l + s->z1_l;
                    s->z1_l = c->b1 * l - c->a1 * yl + s->z2_l;
                    s->z2_l = c->b2 * l - c->a2 * yl;

                    float yr = c->b0 * r + s->z1_r;
                    s->z1_r = c->b1 * r - c->a1 * yr + s->z2_r;
                    s->z2_r = c->b2 * r - c->a2 * yr;
                    l = yl;
                    r = yr;
                }
            }
        }

        if (p.loudness) {
            float energy = 0.5f * (l * l + r * r);
            rt->rms_sq += (energy - rt->rms_sq) * 0.0001f;
            float rms = sqrtf(rt->rms_sq);
            if (rms < 0.015f) rms = 0.015f;
            float desired = clamp_f(0.18f / rms, 0.4f, 2.8f);
            rt->loudness_gain += (desired - rt->loudness_gain) * 0.00005f;
            l *= rt->loudness_gain;
            r *= rt->loudness_gain;
        }

        rt->cur_gain += (p.target_gain - rt->cur_gain) * 0.002f;
        l *= rt->cur_gain;
        r *= rt->cur_gain;

        buf[f * 2] = soft_clip(l);
        buf[f * 2 + 1] = soft_clip(r);
    }
}

void sb_equal_power_gains(float progress, float *out_g, float *in_g) {
    float t = clamp_f(progress, 0.0f, 1.0f);
    float angle = t * (float)(M_PI * 0.5);
    *out_g = cosf(angle);
    *in_g = sinf(angle);
}

size_t sb_find_first_non_silent_frame(const float *interleaved, size_t sample_count, float threshold) {
    size_t frames = sample_count / 2;
    for (size_t i = 0; i < frames; i++) {
        float al = fabsf(interleaved[i * 2]);
        float ar = fabsf(interleaved[i * 2 + 1]);
        if ((al > ar ? al : ar) >= threshold) return i;
    }
    return SIZE_MAX;
}

void sb_apply_fade_in(float *interleaved, size_t sample_count,
                      size_t fade_offset, size_t total_fade_frames) {
    if (total_fade_frames == 0 || fade_offset >= total_fade_frames) return;
    float denom = (float)total_fade_frames;
    size_t frames = sample_count / 2;
    for (size_t i = 0; i < frames; i++) {
        size_t frame = fade_offset + i;
        if (frame >= total_fade_frames) break;
        float g = (float)frame / denom;
        interleaved[i * 2] *= g;
        interleaved[i * 2 + 1] *= g;
    }
}

uint64_t sb_update_trailing_silence(const float *interleaved, size_t sample_count,
                                    float threshold, uint64_t consecutive_silent) {
    size_t frames = sample_count / 2;
    for (size_t i = 0; i < frames; i++) {
        float al = fabsf(interleaved[i * 2]);
        float ar = fabsf(interleaved[i * 2 + 1]);
        if ((al > ar ? al : ar) < threshold) {
            consecutive_silent++;
        } else {
            consecutive_silent = 0;
        }
    }
    return consecutive_silent;
}

size_t sb_mix_crossfade_frames(const float *out_pcm, size_t out_samples,
                               const float *in_pcm, size_t in_samples,
                               float *dest, uint64_t mixed_frames,
                               uint64_t total_frames, float out_rel_gain) {
    size_t n_frames = in_samples / 2;
    size_t out_frames = out_samples / 2;
    float denom = (float)(total_frames > 0 ? total_frames : 1);

    for (size_t i = 0; i < n_frames; i++) {
        float progress = (float)(mixed_frames + (uint64_t)i) / denom;
        float g_out = 0.0f, g_in = 0.0f;
        sb_equal_power_gains(progress, &g_out, &g_in);
        float ol = (i < out_frames) ? out_pcm[i * 2] : 0.0f;
        float or_ = (i < out_frames) ? out_pcm[i * 2 + 1] : 0.0f;
        float il = in_pcm[i * 2];
        float ir = in_pcm[i * 2 + 1];
        dest[i * 2] = clamp_f(ol * g_out * out_rel_gain + il * g_in, -1.0f, 1.0f);
        dest[i * 2 + 1] = clamp_f(or_ * g_out * out_rel_gain + ir * g_in, -1.0f, 1.0f);
    }
    return n_frames;
}
