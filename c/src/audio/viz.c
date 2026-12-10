#include "audio/viz.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

bool sb_viz_tap_init(sb_viz_tap_t *tap) {
    atomic_init(&tap->enabled, false);
    atomic_init(&tap->sample_rate, 48000U);
    return sb_ring_init(&tap->ring, 4096);
}

void sb_viz_tap_free(sb_viz_tap_t *tap) {
    if (!tap) return;
    sb_ring_free(&tap->ring);
}

void sb_viz_tap_set_enabled(sb_viz_tap_t *tap, bool enabled) {
    bool prev = atomic_exchange_explicit(&tap->enabled, enabled, memory_order_release);
    if (!enabled && prev) {
        sb_ring_clear(&tap->ring);
    }
}

void sb_viz_tap_set_sample_rate(sb_viz_tap_t *tap, uint32_t sr) {
    atomic_store_explicit(&tap->sample_rate, sr > 8000 ? sr : 8000, memory_order_relaxed);
}

uint32_t sb_viz_tap_sample_rate(const sb_viz_tap_t *tap) {
    return atomic_load_explicit(&tap->sample_rate, memory_order_relaxed);
}

void sb_viz_tap_push_stereo(sb_viz_tap_t *tap, const float *interleaved,
                            size_t sample_count, float cur_gain) {
    if (!atomic_load_explicit(&tap->enabled, memory_order_relaxed) || sample_count < 2) {
        return;
    }
    float scale = 0.0f;
    if (cur_gain > 0.008f) {
        scale = 1.0f / cur_gain;
        if (scale > 16.0f) scale = 16.0f;
    }
    (void)sb_ring_push_stereo_mono(&tap->ring, interleaved, sample_count, scale);
}

size_t sb_viz_tap_pop_mono(sb_viz_tap_t *tap, float *dst, size_t count) {
    return sb_ring_pop(&tap->ring, dst, count);
}

static uint8_t smooth_u8(float *cur, float target, float attack, float release) {
    float alpha = (target > *cur) ? attack : release;
    float next = *cur + (target - *cur) * alpha;
    *cur = (next < 0.008f) ? 0.0f : next;
    float v = roundf(*cur * 100.0f);
    if (v < 0.0f) v = 0.0f;
    if (v > 100.0f) v = 100.0f;
    return (uint8_t)v;
}

static void decay_u8(float *smooth, uint8_t *out, size_t n, float factor) {
    for (size_t i = 0; i < n; i++) {
        smooth[i] *= factor;
        if (smooth[i] < 0.01f) smooth[i] = 0.0f;
        float v = roundf(smooth[i] * 100.0f);
        if (v < 0.0f) v = 0.0f;
        if (v > 100.0f) v = 100.0f;
        out[i] = (uint8_t)v;
    }
}

static void push_history(float history[SB_VIZ_FFT_SIZE], const float *samples, size_t count) {
    if (count >= SB_VIZ_FFT_SIZE) {
        memcpy(history, samples + (count - SB_VIZ_FFT_SIZE), SB_VIZ_FFT_SIZE * sizeof(float));
    } else if (count > 0) {
        memmove(history, history + count, (SB_VIZ_FFT_SIZE - count) * sizeof(float));
        memcpy(history + (SB_VIZ_FFT_SIZE - count), samples, count * sizeof(float));
    }
}

static void fft_in_place(float *re, float *im, size_t n) {
    size_t j = 0;
    for (size_t i = 1; i < n; i++) {
        size_t bit = n >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }

    for (size_t len = 2; len <= n; len <<= 1) {
        size_t half = len >> 1;
        float angle = -2.0f * (float)M_PI / (float)len;
        float w_step_re = cosf(angle);
        float w_step_im = sinf(angle);

        for (size_t i = 0; i < n; i += len) {
            float w_re = 1.0f, w_im = 0.0f;
            for (size_t k = 0; k < half; k++) {
                float u_re = re[i + k];
                float u_im = im[i + k];
                float v_re = re[i + k + half] * w_re - im[i + k + half] * w_im;
                float v_im = re[i + k + half] * w_im + im[i + k + half] * w_re;

                re[i + k] = u_re + v_re;
                im[i + k] = u_im + v_im;
                re[i + k + half] = u_re - v_re;
                im[i + k + half] = u_im - v_im;

                float nw_re = w_re * w_step_re - w_im * w_step_im;
                float nw_im = w_re * w_step_im + w_im * w_step_re;
                w_re = nw_re;
                w_im = nw_im;
            }
        }
    }
}

void sb_viz_analyzer_init(sb_viz_analyzer_t *a) {
    memset(a, 0, sizeof(*a));
    float denom = (float)(SB_VIZ_FFT_SIZE - 1);
    for (size_t i = 0; i < SB_VIZ_FFT_SIZE; i++) {
        a->window[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / denom));
    }
}

static void analyze_window(sb_viz_analyzer_t *a, uint32_t sample_rate, sb_viz_frame_t *out) {
    for (size_t i = 0; i < SB_VIZ_FFT_SIZE; i++) {
        a->fft_re[i] = a->history[i] * a->window[i];
        a->fft_im[i] = 0.0f;
    }
    fft_in_place(a->fft_re, a->fft_im, SB_VIZ_FFT_SIZE);

    float sr = (float)(sample_rate > 8000 ? sample_rate : 8000);
    float f_min = 45.0f;
    float f_max = sr * 0.46f;
    if (f_max > 16000.0f) f_max = 16000.0f;
    if (f_max < f_min * 2.0f) f_max = f_min * 2.0f;
    float log_ratio = logf(f_max / f_min);
    size_t half = SB_VIZ_FFT_SIZE / 2;
    float norm = 4.0f / (float)SB_VIZ_FFT_SIZE;

    for (size_t b = 0; b < SB_VIZ_BARS; b++) {
        float t0 = (float)b / (float)SB_VIZ_BARS;
        float t1 = (float)(b + 1) / (float)SB_VIZ_BARS;
        float f0 = f_min * expf(log_ratio * t0);
        float f1 = f_min * expf(log_ratio * t1);

        float b0f = floorf(f0 * (float)SB_VIZ_FFT_SIZE / sr);
        if (b0f < 1.0f) b0f = 1.0f;
        if (b0f > (float)(half - 1)) b0f = (float)(half - 1);
        size_t bin0 = (size_t)b0f;

        float b1f = ceilf(f1 * (float)SB_VIZ_FFT_SIZE / sr);
        if (b1f < (float)(bin0 + 1)) b1f = (float)(bin0 + 1);
        if (b1f > (float)half) b1f = (float)half;
        size_t bin1 = (size_t)b1f;

        float sum_sq = 0.0f;
        for (size_t k = bin0; k < bin1; k++) {
            sum_sq += a->fft_re[k] * a->fft_re[k] + a->fft_im[k] * a->fft_im[k];
        }
        float mag = sqrtf(sum_sq / (float)(bin1 - bin0)) * norm;
        float db = (mag > 1e-6f) ? (20.0f * log10f(mag) + 6.0f * t0) : -100.0f;
        float level = (db + 52.0f) / 48.0f;
        if (level < 0.0f) level = 0.0f;
        if (level > 1.0f) level = 1.0f;
        out->bars[b] = smooth_u8(&a->smooth_bars[b], level, 0.68f, 0.24f);
    }

    size_t chunk_len = SB_VIZ_FFT_SIZE / SB_VIZ_WAVE;
    for (size_t i = 0; i < SB_VIZ_WAVE; i++) {
        const float *sl = a->history + i * chunk_len;
        float peak = 0.0f, sum_sq = 0.0f;
        for (size_t k = 0; k < chunk_len; k++) {
            float av = fabsf(sl[k]);
            if (av > peak) peak = av;
            sum_sq += sl[k] * sl[k];
        }
        float rms = sqrtf(sum_sq / (float)chunk_len);
        float amp = 0.55f * peak + 0.45f * rms;
        if (amp > 1.0f) amp = 1.0f;
        if (amp < 0.0f) amp = 0.0f;
        amp = powf(amp, 0.65f);
        out->wave[i] = smooth_u8(&a->smooth_wave[i], amp, 0.72f, 0.28f);
    }
}

void sb_viz_analyzer_tick(sb_viz_analyzer_t *a, sb_viz_tap_t *tap, sb_viz_frame_t *out) {
    float drain[SB_VIZ_FFT_SIZE];
    size_t total = 0;
    for (;;) {
        size_t n = sb_viz_tap_pop_mono(tap, drain, SB_VIZ_FFT_SIZE);
        if (n == 0) break;
        total += n;
        push_history(a->history, drain, n);
        if (n < SB_VIZ_FFT_SIZE) break;
    }
    if (total == 0) {
        decay_u8(a->smooth_bars, out->bars, SB_VIZ_BARS, 0.72f);
        decay_u8(a->smooth_wave, out->wave, SB_VIZ_WAVE, 0.70f);
        return;
    }
    analyze_window(a, sb_viz_tap_sample_rate(tap), out);
}

void sb_viz_analyzer_feed(sb_viz_analyzer_t *a, const float *samples, size_t count,
                          uint32_t sample_rate, sb_viz_frame_t *out) {
    push_history(a->history, samples, count);
    analyze_window(a, sample_rate, out);
}

bool sb_viz_frame_is_silent(const sb_viz_frame_t *f) {
    for (size_t i = 0; i < SB_VIZ_BARS; i++) if (f->bars[i] != 0) return false;
    for (size_t i = 0; i < SB_VIZ_WAVE; i++) if (f->wave[i] != 0) return false;
    return true;
}

bool sb_viz_frame_write_json(sb_jw_t *jw, const sb_viz_frame_t *f) {
    sb_jw_obj_begin(jw);
    sb_jw_key(jw, "bars");
    sb_jw_arr_begin(jw);
    for (size_t i = 0; i < SB_VIZ_BARS; i++) sb_jw_u64(jw, f->bars[i]);
    sb_jw_arr_end(jw);
    sb_jw_key(jw, "wave");
    sb_jw_arr_begin(jw);
    for (size_t i = 0; i < SB_VIZ_WAVE; i++) sb_jw_u64(jw, f->wave[i]);
    sb_jw_arr_end(jw);
    return sb_jw_obj_end(jw);
}
