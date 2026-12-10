#ifndef SB_APP_PERSIST_H
#define SB_APP_PERSIST_H

#include "core/model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char account_key[256];
    sb_track_list_t queue;
    bool has_index;
    size_t index;
    char *continuation;
    double position;
    double duration;
    bool playing;
    uint8_t volume;
    bool muted;
    sb_repeat_mode_t repeat;
    bool shuffled;
    sb_eq_config_t eq;
    uint64_t saved_at_ms;
} sb_persisted_state_t;

void sb_persisted_state_init(sb_persisted_state_t *st);
void sb_persisted_state_free(sb_persisted_state_t *st);

bool sb_persist_save(const char *data_dir, const sb_persisted_state_t *st);
bool sb_persist_load(const char *data_dir, const char *expected_account_key,
                     sb_persisted_state_t *out);
void sb_persist_clear(const char *data_dir);

#endif /* SB_APP_PERSIST_H */
