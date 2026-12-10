#ifndef SB_YTM_STREAM_H
#define SB_YTM_STREAM_H

#include "core/buf.h"
#include "core/error.h"
#include "core/model.h"
#include "ytm/ejs.h"
#include "ytm/innertube.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct sb_stream_resolver sb_stream_resolver_t;

typedef struct {
    char *url;
    char *user_agent;
    uint32_t itag;
    char *mime;
    double duration_secs;
    bool has_loudness_db;
    double loudness_db;
    char *title;
    char *author;
} sb_resolved_stream_t;

void sb_resolved_stream_free(sb_resolved_stream_t *s);
bool sb_resolved_stream_clone(const sb_resolved_stream_t *src, sb_resolved_stream_t *dst);
void sb_resolved_stream_backfill_track(const sb_resolved_stream_t *s, sb_track_t *track);

sb_stream_resolver_t *sb_stream_resolver_new(sb_innertube_t *innertube, sb_ejs_t *ejs);
void sb_stream_resolver_free(sb_stream_resolver_t *r);

void sb_stream_resolver_set_fallback_origin(sb_stream_resolver_t *r, const char *origin);
void sb_stream_resolver_invalidate(sb_stream_resolver_t *r, const char *video_id);
void sb_stream_resolver_clear_cache(sb_stream_resolver_t *r);

bool sb_stream_resolve(sb_stream_resolver_t *r, const char *video_id,
                       sb_resolved_stream_t *out, sb_err_t *err);

/* Query & format helpers exposed for unit tests. */
bool sb_url_query_param(const char *url, const char *key, sb_buf_t *out);
bool sb_url_set_query_param(const char *url, const char *key, const char *val,
                            bool encode_val, sb_buf_t *out);
const sb_json_t *sb_stream_pick_best_format(const sb_json_t *formats_arr, bool require_direct_url);
bool sb_stream_extract_loudness_db(const sb_json_t *player, const sb_json_t *best, double *out_db);

#endif /* SB_YTM_STREAM_H */
