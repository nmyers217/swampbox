#ifndef SB_DESKTOP_MPRIS_H
#define SB_DESKTOP_MPRIS_H

#include "core/buf.h"
#include "core/loop.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct sb_mpris sb_mpris_t;

typedef enum {
    SB_MPRIS_PLAY = 1,
    SB_MPRIS_PAUSE = 2,
    SB_MPRIS_PLAY_PAUSE = 3,
    SB_MPRIS_STOP = 4,
    SB_MPRIS_NEXT = 5,
    SB_MPRIS_PREVIOUS = 6,
    SB_MPRIS_SEEK_REL = 7,
    SB_MPRIS_SET_POS = 8,
    SB_MPRIS_SET_VOL = 9
} sb_mpris_cmd_t;

typedef struct {
    bool playing;
    bool has_track;
    const char *video_id;
    const char *title;
    const char *const *artists;
    size_t artist_count;
    const char *album;
    const char *art_url;
    double position_secs;
    double duration_secs;
    uint8_t volume;
    bool can_next;
    bool can_prev;
    const char *loop_status; /* "None", "Playlist", "Track" */
    bool shuffle;
} sb_mpris_state_t;

typedef void (*sb_mpris_cmd_fn)(sb_mpris_cmd_t cmd, double arg, void *ud);

/*
 * Start raw Unix-socket MPRIS2 service on the session D-Bus
 * (`org.mpris.MediaPlayer2.swampbox` at `/org/mpris/MediaPlayer2`).
 * Registers fd directly on `loop` (zero extra threads, zero libsystemd).
 * Returns NULL cleanly if no session bus is available.
 */
sb_mpris_t *sb_mpris_start(sb_loop_t *loop, sb_mpris_cmd_fn on_cmd, void *ud);
void sb_mpris_free(sb_mpris_t *m);

/* Update state and emit org.freedesktop.DBus.Properties.PropertiesChanged for changes. */
void sb_mpris_update(sb_mpris_t *m, const sb_mpris_state_t *next);

/* Pure D-Bus wire helpers exposed for unit testing. */
bool sb_mpris_parse_bus_addr(const char *addr, char *path_out, size_t path_cap, bool *is_abstract);
bool sb_mpris_build_test_properties_changed(const sb_mpris_state_t *st, sb_buf_t *out);

#endif /* SB_DESKTOP_MPRIS_H */
