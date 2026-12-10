#ifndef SB_CORE_MODEL_H
#define SB_CORE_MODEL_H

#include "core/buf.h"
#include "core/json.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SB_ENGINE_STOPPED = 0,
    SB_ENGINE_STARTING,
    SB_ENGINE_READY,
    SB_ENGINE_SIGNIN,
    SB_ENGINE_ERROR
} sb_engine_status_t;

typedef enum {
    SB_REPEAT_NONE = 0,
    SB_REPEAT_ALL,
    SB_REPEAT_ONE
} sb_repeat_mode_t;

typedef enum {
    SB_LIKE_INDIFFERENT = 0,
    SB_LIKE_LIKE,
    SB_LIKE_DISLIKE
} sb_like_status_t;

typedef enum {
    SB_TRANSPORT_PLAY = 0,
    SB_TRANSPORT_PAUSE,
    SB_TRANSPORT_TOGGLE,
    SB_TRANSPORT_NEXT,
    SB_TRANSPORT_PREVIOUS
} sb_transport_t;

typedef enum {
    SB_LIB_PLAYLISTS = 0,
    SB_LIB_SONGS,
    SB_LIB_ALBUMS,
    SB_LIB_ARTISTS,
    SB_LIB_HISTORY
} sb_library_section_t;

typedef enum {
    SB_QADD_NEXT = 0,
    SB_QADD_END
} sb_queue_add_mode_t;

typedef enum {
    SB_SEARCH_SONGS = 0,
    SB_SEARCH_VIDEOS,
    SB_SEARCH_ALBUMS,
    SB_SEARCH_ARTISTS,
    SB_SEARCH_PLAYLISTS
} sb_search_filter_t;

const char *sb_engine_status_str(sb_engine_status_t s);
const char *sb_repeat_mode_str(sb_repeat_mode_t m);
bool sb_repeat_mode_parse(const char *s, sb_repeat_mode_t *out);
const char *sb_like_status_str(sb_like_status_t l);
bool sb_like_status_parse(const char *s, sb_like_status_t *out);
bool sb_transport_parse(const char *s, sb_transport_t *out);
bool sb_library_section_parse(const char *s, sb_library_section_t *out);
bool sb_queue_add_mode_parse(const char *s, sb_queue_add_mode_t *out);
bool sb_search_filter_parse(const char *s, sb_search_filter_t *out);

typedef struct {
    char *name;
    char *id;
} sb_track_ref_t;

typedef struct {
    char *kind;
    char *video_id;
    char *title;
    sb_track_ref_t *artists;
    size_t artist_count;
    bool has_album;
    sb_track_ref_t album;
    double duration;
    char *thumb;
    char *playlist_id;
    char *params;
    char *like_status; /* NULL if omitted */
    char *radio_json;  /* raw JSON object or NULL */
} sb_track_t;

typedef struct {
    sb_track_t *items;
    size_t len;
    size_t cap;
} sb_track_list_t;

typedef struct {
    char *name;
    char *handle;
    char *avatar;
    char *page_id;
    bool selected;
} sb_account_channel_t;

typedef struct {
    bool enabled;
    double bands[10];
    double preamp;
    bool loudness;
} sb_eq_config_t;

typedef struct {
    bool start_paused;
    bool has_start_volume;
    uint8_t start_volume;
    char browser[256];
    bool normalize_loudness;
    uint8_t crossfade_secs;
    bool trim_silence;
    uint64_t offline_max_mb;
} sb_start_config_t;

void sb_track_init(sb_track_t *t);
void sb_track_free(sb_track_t *t);
bool sb_track_clone(const sb_track_t *src, sb_track_t *dst);
bool sb_track_minimal(sb_track_t *t, const char *video_id, const char *playlist_id, const char *params);
bool sb_track_add_artist(sb_track_t *t, const char *name, const char *id);
bool sb_track_from_json(const sb_json_t *obj, sb_track_t *out);
bool sb_track_write_json(sb_jw_t *jw, const sb_track_t *t);
void sb_track_format_artists(const sb_track_t *t, sb_buf_t *out);

void sb_track_list_init(sb_track_list_t *l);
void sb_track_list_free(sb_track_list_t *l);
bool sb_track_list_push_take(sb_track_list_t *l, sb_track_t *t);
bool sb_track_list_push_clone(sb_track_list_t *l, const sb_track_t *t);
bool sb_track_list_clone(const sb_track_list_t *src, sb_track_list_t *dst);

void sb_channel_free(sb_account_channel_t *ch);
bool sb_channel_write_json(sb_jw_t *jw, const sb_account_channel_t *ch);

void sb_eq_config_init(sb_eq_config_t *eq);
bool sb_eq_config_from_json(const sb_json_t *obj, sb_eq_config_t *out);
bool sb_eq_config_write_json(sb_jw_t *jw, const sb_eq_config_t *eq);

void sb_start_config_init(sb_start_config_t *cfg);
void sb_start_config_from_json(const sb_json_t *obj, sb_start_config_t *out);

#endif /* SB_CORE_MODEL_H */
