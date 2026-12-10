#ifndef SB_AUDIO_DSP_H
#define SB_AUDIO_DSP_H

#include "core/model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_SILENCE_THRESHOLD 0.0031623f

typedef struct {
    float b0, b1, b2, a1, a2;
} sb_biquad_coeffs_t;

typedef struct {
    float z1_l, z2_l, z1_r, z2_r;
} sb_biquad_state_t;

typedef struct {
    bool eq_enabled;
    float preamp_gain;
    sb_biquad_coeffs_t bands[10];
    bool band_active[10];
    bool loudness;
    float target_gain;
} sb_dsp_params_t;

typedef struct {
    sb_dsp_params_t params;
    uint64_t seen_version;
    sb_biquad_state_t states[10];
    float cur_gain;
    float rms_sq;
    float loudness_gain;
} sb_rt_dsp_t;

float sb_loudness_norm_gain(bool has_db, double loudness_db, bool enabled);

void sb_dsp_params_build(sb_dsp_params_t *out, const sb_eq_config_t *eq,
                         uint8_t volume, bool muted,
                         bool has_loudness_db, double track_loudness_db,
                         bool normalize_loudness, uint32_t sample_rate);

void sb_rt_dsp_init(sb_rt_dsp_t *rt, const sb_dsp_params_t *params, uint64_t version);
void sb_rt_dsp_process_interleaved(sb_rt_dsp_t *rt, float *buf, size_t sample_count);

void sb_equal_power_gains(float progress, float *out_g, float *in_g);

/* Returns frame index of first non-silent stereo frame, or SIZE_MAX if all silent. */
size_t sb_find_first_non_silent_frame(const float *interleaved, size_t sample_count, float threshold);

void sb_apply_fade_in(float *interleaved, size_t sample_count,
                      size_t fade_offset, size_t total_fade_frames);

uint64_t sb_update_trailing_silence(const float *interleaved, size_t sample_count,
                                    float threshold, uint64_t consecutive_silent);

/* Mix stereo outgoing + incoming into dest (capacity >= in_sample_count). Returns frames mixed. */
size_t sb_mix_crossfade_frames(const float *out_pcm, size_t out_samples,
                               const float *in_pcm, size_t in_samples,
                               float *dest, uint64_t mixed_frames,
                               uint64_t total_frames, float out_rel_gain);

#endif /* SB_AUDIO_DSP_H */
