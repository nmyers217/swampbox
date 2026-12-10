#ifndef SB_DESKTOP_AUDIO_CTL_H
#define SB_DESKTOP_AUDIO_CTL_H

#include "core/error.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Move all PipeWire/PulseAudio sink-inputs belonging to `pid` (or its child processes) to `sink`. */
bool sb_audio_move_streams(uint32_t pid, const char *sink, size_t *moved_out, sb_err_t *err);

#endif /* SB_DESKTOP_AUDIO_CTL_H */
