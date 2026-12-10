#include "net/tls.h"

#include "core/buf.h"
#include "core/log.h"

#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "psa/crypto.h"

static const char *const SYSTEM_CA_PATHS[] = {
    "/etc/ssl/certs/ca-certificates.crt",
    "/etc/pki/tls/certs/ca-bundle.crt",
    "/etc/ssl/ca-bundle.pem",
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
    "/etc/ssl/cert.pem",
};

static const char *ALPN_PROTOS[] = { "http/1.1", NULL };

struct sb_tls_ctx {
    pthread_mutex_t mu;
    bool initialized;
    size_t active_conns;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_x509_crt cacert;
    mbedtls_ssl_config conf;
};

struct sb_tls_conn {
    sb_tls_ctx_t *ctx;
    int fd;
    mbedtls_ssl_context ssl;
};

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "tls error");
    }
}

static int bio_send(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(const int *)ctx;
    ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        }
        return -1;
    }
    return (int)n;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(const int *)ctx;
    ssize_t n = recv(fd, buf, len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }
        return -1;
    }
    return (int)n;
}

static int wait_fd(int fd, short events, uint64_t deadline_ms,
                   sb_cancel_fn cancel_fn, void *cancel_ud,
                   bool *out_timeout, bool *out_cancelled) {
    for (;;) {
        if (cancel_fn && cancel_fn(cancel_ud)) {
            if (out_cancelled) *out_cancelled = true;
            return -2;
        }
        uint64_t now = sb_monotonic_ms();
        if (deadline_ms > 0 && now >= deadline_ms) {
            if (out_timeout) *out_timeout = true;
            return -1;
        }
        int timeout = 100;
        if (deadline_ms > 0) {
            uint64_t rem = deadline_ms - now;
            if (!cancel_fn && rem < 2000) {
                timeout = (int)rem;
            } else if (!cancel_fn) {
                timeout = 2000;
            } else if (rem < 100) {
                timeout = (int)rem;
            }
        }
        struct pollfd pfd = { .fd = fd, .events = events, .revents = 0 };
        int rc = poll(&pfd, 1, timeout);
        if (rc > 0) return 0;
        if (rc < 0 && errno != EINTR) return -3;
    }
}

static bool load_ca_bundle(mbedtls_x509_crt *cacert) {
    const char *env_file = getenv("SSL_CERT_FILE");
    if (env_file && *env_file) {
        if (mbedtls_x509_crt_parse_file(cacert, env_file) >= 0 && cacert->raw.len > 0) {
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(SYSTEM_CA_PATHS) / sizeof(SYSTEM_CA_PATHS[0]); i++) {
        if (access(SYSTEM_CA_PATHS[i], R_OK) == 0) {
            int rc = mbedtls_x509_crt_parse_file(cacert, SYSTEM_CA_PATHS[i]);
            if (rc >= 0 && cacert->raw.len > 0) {
                return true;
            }
        }
    }
    DIR *d = opendir("/etc/ssl/certs");
    if (d) {
        struct dirent *de;
        char path[512];
        while ((de = readdir(d)) != NULL) {
            size_t nlen = strlen(de->d_name);
            if (nlen < 5) continue;
            if (strcmp(de->d_name + nlen - 4, ".pem") != 0 &&
                strcmp(de->d_name + nlen - 4, ".crt") != 0) {
                continue;
            }
            int w = snprintf(path, sizeof(path), "/etc/ssl/certs/%s", de->d_name);
            if (w > 0 && (size_t)w < sizeof(path)) {
                (void)mbedtls_x509_crt_parse_file(cacert, path);
            }
        }
        closedir(d);
    }
    return cacert->raw.len > 0;
}

sb_tls_ctx_t *sb_tls_ctx_new(void) {
    sb_tls_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    pthread_mutex_init(&ctx->mu, NULL);
    return ctx;
}

void sb_tls_ctx_free(sb_tls_ctx_t *ctx) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->mu);
    if (ctx->initialized) {
        mbedtls_ssl_config_free(&ctx->conf);
        mbedtls_x509_crt_free(&ctx->cacert);
        mbedtls_ctr_drbg_free(&ctx->ctr_drbg);
        mbedtls_entropy_free(&ctx->entropy);
        ctx->initialized = false;
    }
    pthread_mutex_unlock(&ctx->mu);
    pthread_mutex_destroy(&ctx->mu);
    free(ctx);
}

static bool ensure_init_locked(sb_tls_ctx_t *ctx, char *err_buf, size_t err_cap) {
    if (ctx->initialized) return true;

    if (psa_crypto_init() != PSA_SUCCESS) {
        set_err(err_buf, err_cap, "psa_crypto_init failed");
        return false;
    }

    mbedtls_entropy_init(&ctx->entropy);
    mbedtls_ctr_drbg_init(&ctx->ctr_drbg);
    mbedtls_x509_crt_init(&ctx->cacert);
    mbedtls_ssl_config_init(&ctx->conf);

    static const unsigned char pers[] = "swampbox-tls";
    if (mbedtls_ctr_drbg_seed(&ctx->ctr_drbg, mbedtls_entropy_func, &ctx->entropy,
                              pers, sizeof(pers) - 1) != 0) {
        goto fail;
    }

    if (!load_ca_bundle(&ctx->cacert)) {
        SB_WARN("tls", "no system CA certificates found");
    }

    if (mbedtls_ssl_config_defaults(&ctx->conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        goto fail;
    }
    mbedtls_ssl_conf_authmode(&ctx->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&ctx->conf, &ctx->cacert, NULL);
    mbedtls_ssl_conf_rng(&ctx->conf, mbedtls_ctr_drbg_random, &ctx->ctr_drbg);
    (void)mbedtls_ssl_conf_alpn_protocols(&ctx->conf, ALPN_PROTOS);

    ctx->initialized = true;
    return true;

fail:
    mbedtls_ssl_config_free(&ctx->conf);
    mbedtls_x509_crt_free(&ctx->cacert);
    mbedtls_ctr_drbg_free(&ctx->ctr_drbg);
    mbedtls_entropy_free(&ctx->entropy);
    set_err(err_buf, err_cap, "mbedTLS init failed");
    return false;
}

bool sb_tls_ctx_ensure_init(sb_tls_ctx_t *ctx, char *err_buf, size_t err_cap) {
    if (!ctx) return false;
    pthread_mutex_lock(&ctx->mu);
    bool was_init = ctx->initialized;
    bool ok = ensure_init_locked(ctx, err_buf, err_cap);
    pthread_mutex_unlock(&ctx->mu);
    if (ok && !was_init) sb_trim_heap();
    return ok;
}

bool sb_tls_ctx_trim_idle(sb_tls_ctx_t *ctx) {
    if (!ctx) return false;
    bool trimmed = false;
    pthread_mutex_lock(&ctx->mu);
    if (ctx->initialized && ctx->active_conns == 0) {
        mbedtls_ssl_config_free(&ctx->conf);
        mbedtls_x509_crt_free(&ctx->cacert);
        mbedtls_ctr_drbg_free(&ctx->ctr_drbg);
        mbedtls_entropy_free(&ctx->entropy);
        ctx->initialized = false;
        trimmed = true;
    }
    pthread_mutex_unlock(&ctx->mu);
    if (trimmed) sb_trim_heap();
    return trimmed;
}

sb_tls_conn_t *sb_tls_connect(sb_tls_ctx_t *ctx, int fd, const char *host,
                              uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                              bool *out_timeout, bool *out_cancelled,
                              char *err_buf, size_t err_cap) {
    if (out_timeout) *out_timeout = false;
    if (out_cancelled) *out_cancelled = false;
    if (!ctx) return NULL;

    pthread_mutex_lock(&ctx->mu);
    bool was_init = ctx->initialized;
    if (!ensure_init_locked(ctx, err_buf, err_cap)) {
        pthread_mutex_unlock(&ctx->mu);
        return NULL;
    }
    ctx->active_conns++;
    pthread_mutex_unlock(&ctx->mu);
    if (!was_init) sb_trim_heap();

    sb_tls_conn_t *conn = calloc(1, sizeof(*conn));
    if (!conn) {
        pthread_mutex_lock(&ctx->mu);
        ctx->active_conns--;
        pthread_mutex_unlock(&ctx->mu);
        set_err(err_buf, err_cap, "OOM allocating TLS connection");
        return NULL;
    }
    conn->ctx = ctx;
    conn->fd = fd;
    mbedtls_ssl_init(&conn->ssl);

    if (mbedtls_ssl_setup(&conn->ssl, &ctx->conf) != 0) {
        set_err(err_buf, err_cap, "mbedtls_ssl_setup failed");
        goto fail;
    }
    if (host && *host) {
        if (mbedtls_ssl_set_hostname(&conn->ssl, host) != 0) {
            set_err(err_buf, err_cap, "mbedtls_ssl_set_hostname failed");
            goto fail;
        }
    }
    mbedtls_ssl_set_bio(&conn->ssl, &conn->fd, bio_send, bio_recv, NULL);

    for (;;) {
        int rc = mbedtls_ssl_handshake(&conn->ssl);
        if (rc == 0) break;
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            short ev = (rc == MBEDTLS_ERR_SSL_WANT_READ) ? POLLIN : POLLOUT;
            int wr = wait_fd(conn->fd, ev, deadline_ms, cancel_fn, cancel_ud,
                             out_timeout, out_cancelled);
            if (wr != 0) {
                set_err(err_buf, err_cap,
                        (out_cancelled && *out_cancelled) ? "TLS handshake cancelled"
                                                          : "TLS handshake timed out");
                goto fail;
            }
            continue;
        }
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "TLS handshake failed (-0x%04x)", (unsigned)(-rc));
        }
        goto fail;
    }

    uint32_t vflags = mbedtls_ssl_get_verify_result(&conn->ssl);
    if (vflags != 0) {
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "TLS cert verify failed (0x%08x)", vflags);
        }
        goto fail;
    }

    return conn;

fail:
    mbedtls_ssl_free(&conn->ssl);
    pthread_mutex_lock(&ctx->mu);
    ctx->active_conns--;
    pthread_mutex_unlock(&ctx->mu);
    free(conn);
    return NULL;
}

ssize_t sb_tls_read(sb_tls_conn_t *conn, void *buf, size_t len,
                    uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                    bool *out_timeout, bool *out_cancelled) {
    if (out_timeout) *out_timeout = false;
    if (out_cancelled) *out_cancelled = false;
    if (!conn || !buf || len == 0) return -1;

    for (;;) {
        int rc = mbedtls_ssl_read(&conn->ssl, (unsigned char *)buf, len);
        if (rc > 0) return (ssize_t)rc;
        if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            short ev = (rc == MBEDTLS_ERR_SSL_WANT_READ) ? POLLIN : POLLOUT;
            if (wait_fd(conn->fd, ev, deadline_ms, cancel_fn, cancel_ud,
                        out_timeout, out_cancelled) != 0) {
                return -1;
            }
            continue;
        }
        if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
            continue;
        }
        return -1;
    }
}

ssize_t sb_tls_write_all(sb_tls_conn_t *conn, const void *buf, size_t len,
                         uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                         bool *out_timeout, bool *out_cancelled) {
    if (out_timeout) *out_timeout = false;
    if (out_cancelled) *out_cancelled = false;
    if (!conn) return -1;

    const unsigned char *p = (const unsigned char *)buf;
    size_t off = 0;
    while (off < len) {
        int rc = mbedtls_ssl_write(&conn->ssl, p + off, len - off);
        if (rc > 0) {
            off += (size_t)rc;
            continue;
        }
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            short ev = (rc == MBEDTLS_ERR_SSL_WANT_READ) ? POLLIN : POLLOUT;
            if (wait_fd(conn->fd, ev, deadline_ms, cancel_fn, cancel_ud,
                        out_timeout, out_cancelled) != 0) {
                return -1;
            }
            continue;
        }
        return -1;
    }
    return (ssize_t)off;
}

int sb_tls_fd(const sb_tls_conn_t *conn) {
    return conn ? conn->fd : -1;
}

void sb_tls_close(sb_tls_conn_t *conn) {
    if (!conn) return;
    sb_tls_ctx_t *ctx = conn->ctx;
    (void)mbedtls_ssl_close_notify(&conn->ssl);
    mbedtls_ssl_free(&conn->ssl);
    if (conn->fd >= 0) {
        close(conn->fd);
        conn->fd = -1;
    }
    if (ctx) {
        pthread_mutex_lock(&ctx->mu);
        if (ctx->active_conns > 0) ctx->active_conns--;
        pthread_mutex_unlock(&ctx->mu);
    }
    free(conn);
}
