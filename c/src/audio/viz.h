#ifndef SB_AUDIO_VIZ_H
#define SB_AUDIO_VIZ_H

#include "audio/ring.h"
#include "core/json.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_VIZ_FFT_SIZE  1024
#define SB_VIZ_BARS      24
#define SB_VIZ_WAVE      32

typedef struct {
    atomic_bool enabled;
    _Atomic uint32_t sample_rate;
    sb_ring_t ring;
} sb_viz_tap_t;

typedef struct {
    uint8_t bars[SB_VIZ_BARS];
    uint8_t wave[SB_VIZ_WAVE];
} sb_viz_frame_t;

typedef struct {
    float history[SB_VIZ_FFT_SIZE];
    float window[SB_VIZ_FFT_SIZE];
    float fft_re[SB_VIZ_FFT_SIZE];
    float fft_im[SB_VIZ_FFT_SIZE];
    float smooth_bars[SB_VIZ_BARS];
    float smooth_wave[SB_VIZ_WAVE];
} sb_viz_analyzer_t;

bool sb_viz_tap_init(sb_viz_tap_t *tap);
void sb_viz_tap_free(sb_viz_tap_t *tap);
void sb_viz_tap_set_enabled(sb_viz_tap_t *tap, bool enabled);
void sb_viz_tap_set_sample_rate(sb_viz_tap_t *tap, uint32_t sr);
uint32_t sb_viz_tap_sample_rate(const sb_viz_tap_t *tap);
void sb_viz_tap_push_stereo(sb_viz_tap_t *tap, const float *interleaved,
                            size_t sample_count, float cur_gain);
size_t sb_viz_tap_pop_mono(sb_viz_tap_t *tap, float *dst, size_t count);

void sb_viz_analyzer_init(sb_viz_analyzer_t *a);
void sb_viz_analyzer_tick(sb_viz_analyzer_t *a, sb_viz_tap_t *tap, sb_viz_frame_t *out);
void sb_viz_analyzer_feed(sb_viz_analyzer_t *a, const float *samples, size_t count,
                          uint32_t sample_rate, sb_viz_frame_t *out);

bool sb_viz_frame_is_silent(const sb_viz_frame_t *f);
bool sb_viz_frame_write_json(sb_jw_t *jw, const sb_viz_frame_t *f);

#endif /* SB_AUDIO_VIZ_H */
