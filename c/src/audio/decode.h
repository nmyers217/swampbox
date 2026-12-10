#ifndef SB_AUDIO_DECODE_H
#define SB_AUDIO_DECODE_H

#include "audio/demux.h"
#include "audio/source.h"
#include "net/http.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_OUTPUT_SAMPLE_RATE 48000U

/* 4-point Catmull-Rom stereo resampler to 48 kHz (exposed for unit tests). */
typedef struct {
    double step;
    double pos;
    float *hist;
    size_t hist_len;
    size_t hist_cap;
    float *scratch;
    size_t scratch_cap;
} sb_resampler_t;

bool sb_resampler_init(sb_resampler_t *rs, uint32_t in_rate);
void sb_resampler_reset(sb_resampler_t *rs);
void sb_resampler_free(sb_resampler_t *rs);
bool sb_resampler_process(sb_resampler_t *rs, const float *in_pcm, size_t in_samples,
                          float **out_buf, size_t *out_len, size_t *out_cap);

typedef struct sb_active_track sb_active_track_t;

sb_active_track_t *sb_track_open(sb_http_t *http, const char *url, const char *user_agent,
                                 sb_cancel_tok_t *cancel, double seek_secs, sb_track_err_t *err);
void sb_track_close(sb_active_track_t *t);

uint32_t sb_track_sample_rate(const sb_active_track_t *t);
double sb_track_duration(const sb_active_track_t *t);
double sb_track_seek_base(const sb_active_track_t *t);
void sb_track_set_seek_base(sb_active_track_t *t, double secs);
double sb_track_decoded_pos(const sb_active_track_t *t);
bool sb_track_eof(const sb_active_track_t *t);
void sb_track_set_eof(sb_active_track_t *t, bool eof);
bool sb_track_ended_emitted(const sb_active_track_t *t);
void sb_track_set_ended_emitted(sb_active_track_t *t, bool emitted);

const float *sb_track_pending(const sb_active_track_t *t, size_t *out_samples);
void sb_track_consume_pending(sb_active_track_t *t, size_t samples);

bool sb_track_seek(sb_active_track_t *t, double secs, double *out_actual, sb_track_err_t *err);

/* Returns 1 if PCM available, 0 on clean EOF, -1 on error. */
int sb_track_ensure_pcm(sb_active_track_t *t, bool trim_silence, bool allow_trailing_trim,
                        sb_track_err_t *err);

#endif /* SB_AUDIO_DECODE_H */
