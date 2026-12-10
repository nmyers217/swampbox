#ifndef SB_YTM_AUTH_H
#define SB_YTM_AUTH_H

#include "core/buf.h"
#include "core/error.h"
#include "net/http.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_YTM_ORIGIN "https://music.youtube.com"
#define SB_CHROME_UA  "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36"

typedef struct {
    char *name;
    char *value;
    char *domain;
} sb_cookie_t;

typedef struct {
    sb_cookie_t *cookies;
    size_t cookie_count;
    char *page_id;
    char *auth_user;
    char *visitor_data;
} sb_session_t;

typedef struct sb_auth sb_auth_t;

void sb_session_init(sb_session_t *s);
void sb_session_free(sb_session_t *s);
bool sb_session_add_cookie(sb_session_t *s, const char *name, const char *value, const char *domain);
bool sb_session_clone(const sb_session_t *src, sb_session_t *dst);

sb_auth_t *sb_auth_load(const char *session_path);
void sb_auth_free(sb_auth_t *auth);

bool sb_auth_is_signed_in(sb_auth_t *auth);
char *sb_auth_get_page_id(sb_auth_t *auth);       /* caller frees, NULL if unset */
char *sb_auth_get_visitor_data(sb_auth_t *auth);  /* caller frees, NULL if unset */

bool sb_auth_set_page_id(sb_auth_t *auth, const char *page_id, sb_err_t *err);
void sb_auth_set_visitor_data(sb_auth_t *auth, const char *visitor);
bool sb_auth_replace_session(sb_auth_t *auth, const sb_session_t *session, sb_err_t *err);
bool sb_auth_clear(sb_auth_t *auth, sb_err_t *err);

bool sb_auth_cookie_header_for(sb_auth_t *auth, const char *host, sb_buf_t *out);
size_t sb_auth_merge_set_cookies(sb_auth_t *auth, const char *default_domain,
                                 const sb_http_resp_t *resp);

/* Build standard YTM request headers into caller's header array (allocated strings, free with helper). */
typedef struct {
    sb_http_hdr_t *items;
    size_t count;
    size_t cap;
} sb_hdr_builder_t;

void sb_hdr_builder_init(sb_hdr_builder_t *b);
void sb_hdr_builder_free(sb_hdr_builder_t *b);
bool sb_hdr_builder_add(sb_hdr_builder_t *b, const char *name, const char *value);

bool sb_auth_apply_ytm_headers(sb_auth_t *auth, sb_hdr_builder_t *hb, bool include_page_id);

/* Refresh Google rotating auth cookies (__Secure-1PSIDTS / 3PSIDTS). */
bool sb_auth_rotate_cookies(sb_auth_t *auth, sb_http_t *http, size_t *updated_out, sb_err_t *err);

/* Pure helpers (exposed for unit tests). */
void sb_auth_compute_sapisidhash(const char *sapisid, const char *origin, uint64_t ts_secs,
                                 char *out, size_t out_cap);
bool sb_auth_parse_set_cookie(const char *raw, const char *default_domain, sb_cookie_t *out);
void sb_cookie_free(sb_cookie_t *c);

/* Blocking OAuth-like Chromium popup + headless CDP cookie extraction. */
bool sb_auth_run_oauth_login(const char *browser_path, const char *temp_profile_dir,
                             atomic_bool *cancel_flag, uint64_t max_wait_ms,
                             sb_session_t *out_session, sb_err_t *err);

#endif /* SB_YTM_AUTH_H */
