#ifndef SB_AUDIO_PW_H
#define SB_AUDIO_PW_H

#include "audio/dsp.h"
#include "audio/ring.h"
#include "audio/viz.h"
#include "core/error.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct sb_pw_out sb_pw_out_t;

/* Open a stereo f32 playback stream directly over $XDG_RUNTIME_DIR/pulse/native
 * (pipewire-pulse native protocol v16 — zero libpipewire/libspa/libdbus/libsystemd). */
sb_pw_out_t *sb_pw_open(uint32_t sample_rate, const sb_dsp_params_t *initial_dsp,
                        bool paused, sb_viz_tap_t *viz_tap, sb_err_t *err);

void sb_pw_close(sb_pw_out_t *pw);

void sb_pw_set_active(sb_pw_out_t *pw, bool active);
void sb_pw_update_dsp(sb_pw_out_t *pw, const sb_dsp_params_t *params);
void sb_pw_clear_ring(sb_pw_out_t *pw);

uint32_t sb_pw_sample_rate(const sb_pw_out_t *pw);
sb_ring_t *sb_pw_ring(sb_pw_out_t *pw);
uint64_t sb_pw_played_frames(const sb_pw_out_t *pw);
void sb_pw_set_played_frames(sb_pw_out_t *pw, uint64_t frames);
bool sb_pw_is_alive(const sb_pw_out_t *pw);

#endif /* SB_AUDIO_PW_H */
