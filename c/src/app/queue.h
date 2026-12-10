#ifndef SB_APP_QUEUE_H
#define SB_APP_QUEUE_H

#include "core/error.h"
#include "core/model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    sb_track_list_t items;
    bool has_index;
    size_t index;
    char *continuation;
    uint64_t version;
} sb_queue_t;

void sb_queue_init(sb_queue_t *q);
void sb_queue_free(sb_queue_t *q);

void sb_queue_clear(sb_queue_t *q);
int64_t sb_queue_json_index(const sb_queue_t *q);
const sb_track_t *sb_queue_current_track(const sb_queue_t *q);
const char *sb_queue_current_video_id(const sb_queue_t *q);

/* Add entries into queue (consumes entries). Returns number of tracks added. */
size_t sb_queue_add(sb_queue_t *q, sb_track_list_t *entries, sb_queue_add_mode_t mode);

/* Move track from `from` to `to`, keeping active index anchored. */
bool sb_queue_move(sb_queue_t *q, size_t from, size_t to, bool *moved_out, sb_err_t *err);

/* Remove track at `idx`, adjusting active index. */
bool sb_queue_remove(sb_queue_t *q, size_t idx, sb_err_t *err);

/* Deterministic LCG Fisher-Yates shuffle matching Rust queue.rs. */
void sb_queue_shuffle_slice(sb_track_t *items, size_t len, uint64_t seed);
void sb_queue_shuffle_tail(sb_queue_t *q, uint64_t seed);

/* Resolve next track index/videoId given repeat mode. */
bool sb_queue_next_track_target(const sb_queue_t *q, sb_repeat_mode_t repeat,
                                size_t *out_idx, const char **out_vid);

/* Replace continuation string (may be NULL or ""). */
void sb_queue_set_continuation(sb_queue_t *q, const char *cont);

#endif /* SB_APP_QUEUE_H */
