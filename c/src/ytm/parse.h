#ifndef SB_YTM_PARSE_H
#define SB_YTM_PARSE_H

#include "core/buf.h"
#include "core/json.h"
#include "core/model.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *lyrics_id;
    char *like_status;
    sb_track_list_t queue;
    char *continuation;
} sb_watch_info_t;

void sb_watch_info_free(sb_watch_info_t *w);

const char *sb_parse_search_filter_params(sb_search_filter_t filter);
const char *sb_parse_library_browse_id(sb_library_section_t section);

void sb_parse_sized_image(const char *raw_url, uint32_t px, sb_buf_t *out);
uint64_t sb_parse_seconds(const char *raw);

/* JSON-emitting parsers (emit exact wire JSON matching Rust parse.rs into out_json). */
bool sb_parse_search(const sb_json_t *data, bool has_filter, sb_buf_t *out_json);
bool sb_parse_suggestions(const sb_json_t *data, sb_buf_t *out_json);
bool sb_parse_browse(const char *browse_id, const sb_json_t *data, sb_buf_t *out_json);
bool sb_parse_grid_token(const sb_json_t *data, sb_buf_t *out_token);
bool sb_parse_grid_page(const sb_json_t *data, uint32_t thumb_px,
                        sb_buf_t *out_items_json, sb_buf_t *out_cont);
bool sb_parse_lyrics(const sb_json_t *timed_data, const sb_json_t *plain_data, sb_buf_t *out_json);
bool sb_parse_account_info(const sb_json_t *data, sb_buf_t *out_json);
bool sb_parse_add_to_playlist(const sb_json_t *data, sb_buf_t *out_json);
const char *sb_parse_playlist_edit_result(const sb_json_t *res);

/* Typed parsers for engine/queue/accounts. */
void sb_parse_watch_info(const sb_json_t *data, sb_watch_info_t *out);
void sb_parse_queue_page(const sb_json_t *data, sb_track_list_t *out_tracks, sb_buf_t *out_cont);
void sb_parse_queue_entries(const sb_json_t *data, sb_track_list_t *out_tracks);
size_t sb_parse_account_channels(const sb_json_t *data, sb_account_channel_t **out_channels);

#endif /* SB_YTM_PARSE_H */
