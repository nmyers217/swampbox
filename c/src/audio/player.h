#ifndef SB_AUDIO_PLAYER_H
#define SB_AUDIO_PLAYER_H

#include "audio/viz.h"
#include "core/error.h"
#include "core/model.h"
#include "net/http.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct sb_player sb_player_t;

typedef enum {
    SB_PEV_STATE = 1,
    SB_PEV_GAPLESS,
    SB_PEV_ENDED,
    SB_PEV_STREAM_EXPIRED,
    SB_PEV_ERROR
} sb_player_event_kind_t;

typedef struct {
    sb_player_event_kind_t kind;
    bool playing;
    bool buffering;
    double position;
    double duration;
    uint64_t seek_epoch;
    char video_id[64];
    char message[256];
} sb_player_event_t;

typedef void (*sb_player_wake_fn)(void *ud);

sb_player_t *sb_player_spawn(sb_http_t *http, sb_player_wake_fn wake_cb, void *wake_ud,
                             sb_err_t *err);
void sb_player_shutdown(sb_player_t *p);

sb_viz_tap_t *sb_player_viz_tap(sb_player_t *p);
uint64_t sb_player_seek_epoch(const sb_player_t *p);

/* Pop next player event (non-blocking). Returns true if an event was popped. */
bool sb_player_pop_event(sb_player_t *p, sb_player_event_t *out);

/* Commands (non-blocking, thread-safe). */
bool sb_player_load_url(sb_player_t *p, const char *video_id, const char *url,
                        const char *user_agent, bool start_paused, double seek_secs,
                        bool has_loudness_db, double loudness_db);
bool sb_player_prefetch_next(sb_player_t *p, const char *video_id, const char *url,
                             const char *user_agent, bool has_loudness_db, double loudness_db);
bool sb_player_clear_prefetch(sb_player_t *p);
bool sb_player_set_paused(sb_player_t *p, bool paused);
bool sb_player_seek(sb_player_t *p, double secs);
bool sb_player_set_volume(sb_player_t *p, uint8_t vol);
bool sb_player_set_muted(sb_player_t *p, bool muted);
bool sb_player_set_eq(sb_player_t *p, const sb_eq_config_t *eq);
bool sb_player_set_normalize_loudness(sb_player_t *p, bool enabled);
bool sb_player_set_crossfade(sb_player_t *p, uint8_t secs);
bool sb_player_set_trim_silence(sb_player_t *p, bool enabled);
bool sb_player_stop(sb_player_t *p);

#endif /* SB_AUDIO_PLAYER_H */
