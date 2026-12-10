#ifndef SB_YTM_INNERTUBE_H
#define SB_YTM_INNERTUBE_H

#include "core/buf.h"
#include "core/error.h"
#include "core/json.h"
#include "net/http.h"
#include "ytm/auth.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    sb_http_t *http;
    sb_auth_t *auth;
    char origin[256]; /* default "https://music.youtube.com"; overridable for E2E mock tests */
} sb_innertube_t;

void sb_innertube_init(sb_innertube_t *it, sb_http_t *http, sb_auth_t *auth);
void sb_innertube_set_origin(sb_innertube_t *it, const char *origin);

/* WEB_REMIX InnerTube POST to <origin>/youtubei/v1/<endpoint>?prettyPrint=false.
 * body_json_obj may be NULL or "{}" or a JSON object string without "context".
 * Parsed JSON response is allocated in out_arena and returned via *out_json. */
bool sb_innertube_call(sb_innertube_t *it, const char *endpoint, const char *body_json_obj,
                       uint32_t timeout_secs, sb_arena_t *out_arena, sb_json_t **out_json,
                       sb_err_t *err);

/* Unauthenticated ANDROID_MUSIC InnerTube POST (used for timed lyrics). */
bool sb_innertube_call_mobile(sb_innertube_t *it, const char *endpoint, const char *body_json_obj,
                              uint32_t timeout_secs, sb_arena_t *out_arena, sb_json_t **out_json,
                              sb_err_t *err);

/* Fetch Google/YouTube Brand Account switcher JSON (strips )]}' prefix). */
bool sb_innertube_get_account_switcher(sb_innertube_t *it, uint32_t timeout_secs,
                                       sb_arena_t *out_arena, sb_json_t **out_json,
                                       sb_err_t *err);

#endif /* SB_YTM_INNERTUBE_H */
