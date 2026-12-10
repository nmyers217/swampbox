#ifndef SB_APP_OFFLINE_H
#define SB_APP_OFFLINE_H

#include "core/buf.h"
#include "core/error.h"
#include "core/model.h"
#include "net/art.h"
#include "net/http.h"
#include "ytm/stream.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct sb_offline sb_offline_t;

typedef struct {
    char *id;
    char *kind;
    char *title;
    char *subtitle;
    char *thumb;
    char *playlist_id;
    char **track_ids;
    size_t track_id_count;
    uint64_t pinned_at_ms;
} sb_offline_collection_t;

typedef void (*sb_offline_emit_fn)(const char *snapshot_json, void *ud);

void sb_offline_collection_free(sb_offline_collection_t *c);

sb_offline_t *sb_offline_new(const char *offline_dir, uint64_t max_bytes, size_t concurrency,
                             sb_http_t *http, sb_stream_resolver_t *streams, sb_art_t *art,
                             sb_offline_emit_fn emit_cb, void *emit_ud);
void sb_offline_free(sb_offline_t *st);

void sb_offline_set_max_bytes(sb_offline_t *st, uint64_t max_bytes);
uint64_t sb_offline_max_bytes(const sb_offline_t *st);

/* If video_id is cached locally and file exists on disk, fill out with file:// URL. */
bool sb_offline_get_playable(sb_offline_t *st, const char *video_id, sb_resolved_stream_t *out);
bool sb_offline_is_cached(sb_offline_t *st, const char *video_id);
bool sb_offline_cached_track(sb_offline_t *st, const char *video_id, sb_track_t *out);

/* Return cached tracks ready for playback (with proxied artwork URLs). */
bool sb_offline_tracks_for_playback(sb_offline_t *st, const char *collection_id,
                                    sb_track_list_t *out);

/* Build offline status snapshot JSON matching Rust offline.rs. */
bool sb_offline_snapshot_json(sb_offline_t *st, sb_buf_t *out);

/* Pin/unpin/clear operations; all write resulting snapshot JSON into out_snapshot. */
bool sb_offline_pin_track(sb_offline_t *st, const sb_track_t *track,
                          sb_buf_t *out_snapshot, sb_err_t *err);
bool sb_offline_pin_collection(sb_offline_t *st, const sb_offline_collection_t *col,
                               const sb_track_list_t *tracks,
                               sb_buf_t *out_snapshot, sb_err_t *err);
bool sb_offline_unpin_track(sb_offline_t *st, const char *video_id,
                            sb_buf_t *out_snapshot, sb_err_t *err);
bool sb_offline_unpin_collection(sb_offline_t *st, const char *collection_id,
                                 sb_buf_t *out_snapshot, sb_err_t *err);
bool sb_offline_clear_all(sb_offline_t *st, sb_buf_t *out_snapshot, sb_err_t *err);

/* Test helper: directly seed a cached track entry into the store. */
bool sb_offline_seed_track_for_test(sb_offline_t *st, const sb_track_t *track,
                                    const char *file_name, uint64_t size_bytes,
                                    const char *mime, uint32_t itag,
                                    bool has_loudness_db, double loudness_db,
                                    bool pinned_direct);
bool sb_offline_seed_collection_for_test(sb_offline_t *st, const sb_offline_collection_t *col);

#endif /* SB_APP_OFFLINE_H */
