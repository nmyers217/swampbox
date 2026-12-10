#ifndef SB_NET_HTTP_H
#define SB_NET_HTTP_H

#include "core/buf.h"
#include "net/tls.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct sb_http sb_http_t;

typedef struct {
    char *name;
    char *value;
} sb_http_hdr_t;

typedef struct {
    const char *method; /* "GET", "POST", "HEAD" (default "GET") */
    const char *url;
    const sb_http_hdr_t *headers;
    size_t header_count;
    const void *body;
    size_t body_len;
    uint32_t timeout_ms;      /* 0 -> 20000 ms */
    size_t max_bytes;         /* 0 -> unlimited */
    bool accept_gzip;         /* default true for memory requests */
    sb_cancel_fn cancel_fn;
    void *cancel_ud;
} sb_http_req_t;

typedef struct {
    uint16_t status;
    sb_http_hdr_t *headers;
    size_t header_count;
    sb_buf_t body;
    bool ok;
    bool timeout;
    bool cancelled;
    bool limit_exceeded;
    char error[256];
} sb_http_resp_t;

typedef struct {
    uint16_t status;
    bool has_content_length;
    uint64_t content_length;
    uint64_t written;
    bool ok;
    bool timeout;
    bool cancelled;
    bool limit_exceeded;
    char error[256];
} sb_http_download_t;

typedef struct {
    bool https;
    char host[256];
    uint16_t port;
    char path_and_query[2048];
} sb_url_t;

sb_http_t *sb_http_new(void);
void sb_http_free(sb_http_t *http);

/* Sweep expired idle keep-alive connections (>90s) and trim heap if any closed. */
size_t sb_http_sweep_idle(sb_http_t *http);

/* Execute an HTTP/HTTPS request and return full response in memory. */
bool sb_http_send(sb_http_t *http, const sb_http_req_t *req, sb_http_resp_t *resp);
void sb_http_resp_free(sb_http_resp_t *resp);

/* Response header helpers (case-insensitive). */
const char *sb_http_resp_header(const sb_http_resp_t *resp, const char *name);
bool sb_http_resp_content_length(const sb_http_resp_t *resp, uint64_t *out);
bool sb_http_resp_is_success(const sb_http_resp_t *resp);

/* Stream response directly to a file path (no gzip decompression). */
bool sb_http_download_to_file(sb_http_t *http, const sb_http_req_t *req,
                              const char *path, uint64_t max_bytes,
                              sb_http_download_t *out);

/* URL & gzip utilities (reused by art proxy, auth, EJS, stream resolver). */
bool sb_url_parse(const char *raw, sb_url_t *out, char *err_buf, size_t err_cap);
bool sb_url_extract_https_host(const char *raw, char *host_out, size_t host_cap);
bool sb_url_percent_encode_unreserved(const char *input, sb_buf_t *out);
bool sb_url_percent_decode_utf8(const char *input, sb_buf_t *out);
bool sb_gzip_decompress(const uint8_t *src, size_t src_len, size_t max_bytes,
                        sb_buf_t *out, bool *limit_exceeded);

#endif /* SB_NET_HTTP_H */
