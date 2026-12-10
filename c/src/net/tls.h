#ifndef SB_NET_TLS_H
#define SB_NET_TLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct sb_tls_ctx sb_tls_ctx_t;
typedef struct sb_tls_conn sb_tls_conn_t;

typedef bool (*sb_cancel_fn)(void *ud);

sb_tls_ctx_t *sb_tls_ctx_new(void);
void sb_tls_ctx_free(sb_tls_ctx_t *ctx);

/* Lazily initialize mbedTLS + system root CA store. Thread-safe. */
bool sb_tls_ctx_ensure_init(sb_tls_ctx_t *ctx, char *err_buf, size_t err_cap);

/* Free parsed CA bundle + TLS config when zero TLS connections are active. */
bool sb_tls_ctx_trim_idle(sb_tls_ctx_t *ctx);

/* Perform TLS 1.2/1.3 client handshake over an already-connected non-blocking TCP fd.
 * Takes ownership of fd ONLY on success; on failure, caller closes fd. */
sb_tls_conn_t *sb_tls_connect(sb_tls_ctx_t *ctx, int fd, const char *host,
                              uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                              bool *out_timeout, bool *out_cancelled,
                              char *err_buf, size_t err_cap);

/* Read up to len bytes. Returns >0 bytes, 0 on clean EOF, -1 on error/timeout/cancel. */
ssize_t sb_tls_read(sb_tls_conn_t *conn, void *buf, size_t len,
                    uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                    bool *out_timeout, bool *out_cancelled);

/* Write all len bytes. Returns len on success, -1 on error/timeout/cancel. */
ssize_t sb_tls_write_all(sb_tls_conn_t *conn, const void *buf, size_t len,
                         uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                         bool *out_timeout, bool *out_cancelled);

int sb_tls_fd(const sb_tls_conn_t *conn);

/* Close TLS session and underlying TCP socket fd. */
void sb_tls_close(sb_tls_conn_t *conn);

#endif /* SB_NET_TLS_H */
