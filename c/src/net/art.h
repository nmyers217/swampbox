#ifndef SB_NET_ART_H
#define SB_NET_ART_H

#include "core/buf.h"
#include "core/error.h"
#include "core/json.h"
#include "core/loop.h"
#include "net/http.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct sb_art sb_art_t;

/* Start loopback artwork cache & HTTP/1.1 keep-alive proxy on 127.0.0.1:0.
 * If loop != NULL, registers listener on loop (zero idle threads).
 * If loop == NULL, spawns a lightweight accept thread until sb_art_free(). */
sb_art_t *sb_art_start(const char *dir, uint64_t max_bytes, size_t max_concurrency,
                       sb_http_t *http, sb_loop_t *loop, sb_err_t *err);

void sb_art_free(sb_art_t *art);

const char *sb_art_base_url(const sb_art_t *art);

/* Validate allowlisted HTTPS artwork URL. */
bool sb_art_validate_url(const char *raw, sb_err_t *err);

/* Convert allowlisted remote HTTPS URL (or already-proxied loopback URL) into loopback proxy URL. */
bool sb_art_proxy_url(const sb_art_t *art, const char *remote, sb_buf_t *out);

/* Recursively rewrite allowlisted thumb/avatar/art/image URLs in a parsed JSON DOM in-place. */
void sb_art_rewrite_json(const sb_art_t *art, sb_arena_t *arena, sb_json_t *root);

/* Download (singleflight + concurrency-limited) and cache artwork to disk, returning file path. */
bool sb_art_fetch_to_disk(sb_art_t *art, const char *raw_url,
                          char *path_out, size_t path_cap, sb_err_t *err);

/* Clear all cached artwork files. */
bool sb_art_clear(sb_art_t *art, uint64_t *removed_out, sb_err_t *err);

#endif /* SB_NET_ART_H */
