#ifndef SB_YTM_EJS_H
#define SB_YTM_EJS_H

#include "core/buf.h"
#include "core/config.h"
#include "core/error.h"
#include "net/http.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct sb_ejs sb_ejs_t;

typedef struct {
    char js_hash[64];
    uint64_t sts;
    char preprocessed_path[SB_PATH_MAX];
} sb_player_meta_t;

sb_ejs_t *sb_ejs_new(const char *cache_dir);
void sb_ejs_free(sb_ejs_t *ejs);

void sb_ejs_invalidate(sb_ejs_t *ejs);

/* Ensure current YouTube Music base.js is preprocessed and sts extracted. */
bool sb_ejs_ensure_player(sb_ejs_t *ejs, sb_http_t *http, const char *origin,
                          const char *cookies, sb_player_meta_t *out_meta, sb_err_t *err);

/* Solve n and/or sig challenges on the idle-exiting QuickJS worker thread.
 * Caller frees *out_n and *out_sig if non-NULL. */
bool sb_ejs_solve(sb_ejs_t *ejs, const sb_player_meta_t *meta,
                  const char *n_val, const char *sig_val,
                  char **out_n, char **out_sig, sb_err_t *err);

/* Exposed helpers for unit tests & subprocess worker. */
void sb_ejs_set_subprocess_mode(bool enabled);
void sb_ejs_reap_idle(sb_ejs_t *ejs);
int sb_ejs_worker_main_stdio(const char *cache_dir);
bool sb_ejs_extract_js_url(const char *html, char *out, size_t out_cap);
void sb_ejs_extract_player_hash(const char *js_path, char *out, size_t out_cap);
bool sb_ejs_extract_sts(const char *base_js, uint64_t *out_sts);

#endif /* SB_YTM_EJS_H */
