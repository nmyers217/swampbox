#include "net/http.h"

#include "core/log.h"
#include "net/dns.h"
#include "miniz_tinfl.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define HTTP_CONNECT_TIMEOUT_MS 10000U
#define HTTP_POOL_IDLE_TTL_MS   30000ULL
#define HTTP_POOL_MAX_PER_HOST  3
#define HTTP_POOL_MAX_TOTAL     8
#define HTTP_MAX_REDIRECTS      10
#define HTTP_MAX_HEADERS        128
#define HTTP_MAX_HDR_LINE       16384
#define HTTP_RBUF_CAP           16384

typedef struct {
    bool is_tls;
    int fd;
    sb_tls_conn_t *tls;
    uint8_t rbuf[HTTP_RBUF_CAP];
    size_t rpos;
    size_t rlen;
} http_conn_t;

typedef struct {
    bool https;
    char host[256];
    uint16_t port;
    http_conn_t *conn;
    uint64_t idle_since_ms;
} pool_entry_t;

struct sb_http {
    sb_dns_t *dns;
    sb_tls_ctx_t *tls;
    pthread_mutex_t pool_mu;
    pool_entry_t pool[HTTP_POOL_MAX_TOTAL];
    size_t pool_count;
};

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static void conn_close(http_conn_t *c) {
    if (!c) return;
    if (c->is_tls) {
        sb_tls_close(c->tls);
    } else if (c->fd >= 0) {
        close(c->fd);
    }
    free(c);
}

static bool conn_is_idle_alive(const http_conn_t *c) {
    if (!c) return false;
    int fd = c->is_tls ? sb_tls_fd(c->tls) : c->fd;
    if (fd < 0) return false;
    uint8_t b = 0;
    ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) return false; /* Peer sent TCP FIN */
    if (n > 0) return c->is_tls; /* TLS 1.3 NewSessionTicket is normal; plain bytes are desync */
    return (errno == EAGAIN || errno == EWOULDBLOCK);
}

static int wait_plain_fd(int fd, short events, uint64_t deadline_ms,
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
            if (!cancel_fn && rem < 2000) timeout = (int)rem;
            else if (!cancel_fn) timeout = 2000;
            else if (rem < 100) timeout = (int)rem;
        }
        struct pollfd pfd = { .fd = fd, .events = events, .revents = 0 };
        int rc = poll(&pfd, 1, timeout);
        if (rc > 0) return 0;
        if (rc < 0 && errno != EINTR) return -3;
    }
}

static ssize_t conn_raw_read(http_conn_t *c, void *buf, size_t len,
                             uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                             bool *out_timeout, bool *out_cancelled) {
    if (c->is_tls) {
        return sb_tls_read(c->tls, buf, len, deadline_ms, cancel_fn, cancel_ud,
                           out_timeout, out_cancelled);
    }
    for (;;) {
        ssize_t n = recv(c->fd, buf, len, 0);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (wait_plain_fd(c->fd, POLLIN, deadline_ms, cancel_fn, cancel_ud,
                              out_timeout, out_cancelled) != 0) {
                return -1;
            }
            continue;
        }
        return -1;
    }
}

static ssize_t conn_write_all(http_conn_t *c, const void *buf, size_t len,
                              uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                              bool *out_timeout, bool *out_cancelled) {
    if (c->is_tls) {
        return sb_tls_write_all(c->tls, buf, len, deadline_ms, cancel_fn, cancel_ud,
                                out_timeout, out_cancelled);
    }
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(c->fd, p + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (wait_plain_fd(c->fd, POLLOUT, deadline_ms, cancel_fn, cancel_ud,
                              out_timeout, out_cancelled) != 0) {
                return -1;
            }
            continue;
        }
        return -1;
    }
    return (ssize_t)off;
}

static ssize_t conn_read_buf(http_conn_t *c, void *dst, size_t len,
                             uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                             bool *out_timeout, bool *out_cancelled) {
    if (c->rpos < c->rlen) {
        size_t avail = c->rlen - c->rpos;
        size_t take = avail < len ? avail : len;
        memcpy(dst, c->rbuf + c->rpos, take);
        c->rpos += take;
        if (c->rpos == c->rlen) c->rpos = c->rlen = 0;
        return (ssize_t)take;
    }
    if (len >= HTTP_RBUF_CAP) {
        return conn_raw_read(c, dst, len, deadline_ms, cancel_fn, cancel_ud,
                             out_timeout, out_cancelled);
    }
    ssize_t n = conn_raw_read(c, c->rbuf, HTTP_RBUF_CAP, deadline_ms, cancel_fn, cancel_ud,
                              out_timeout, out_cancelled);
    if (n <= 0) return n;
    c->rpos = 0;
    c->rlen = (size_t)n;
    size_t take = c->rlen < len ? c->rlen : len;
    memcpy(dst, c->rbuf, take);
    c->rpos = take;
    if (c->rpos == c->rlen) c->rpos = c->rlen = 0;
    return (ssize_t)take;
}

/* Read line up to '\n', trimming trailing \r\n. Returns 1 on line, 0 on clean EOF, -1 on error. */
static int conn_read_line(http_conn_t *c, sb_buf_t *line,
                          uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                          bool *out_timeout, bool *out_cancelled) {
    sb_buf_clear(line);
    for (;;) {
        if (c->rpos < c->rlen) {
            uint8_t *start = c->rbuf + c->rpos;
            size_t avail = c->rlen - c->rpos;
            uint8_t *nl = memchr(start, '\n', avail);
            if (nl) {
                size_t chunk = (size_t)(nl - start) + 1;
                if (line->len + chunk > HTTP_MAX_HDR_LINE) return -1;
                if (!sb_buf_append(line, start, chunk)) return -1;
                c->rpos += chunk;
                if (c->rpos == c->rlen) c->rpos = c->rlen = 0;
                while (line->len > 0 &&
                       (line->data[line->len - 1] == '\n' || line->data[line->len - 1] == '\r')) {
                    line->data[--line->len] = '\0';
                }
                return 1;
            }
            if (line->len + avail > HTTP_MAX_HDR_LINE) return -1;
            if (!sb_buf_append(line, start, avail)) return -1;
            c->rpos = c->rlen = 0;
        }

        ssize_t n = conn_raw_read(c, c->rbuf, HTTP_RBUF_CAP, deadline_ms, cancel_fn, cancel_ud,
                                  out_timeout, out_cancelled);
        if (n < 0) return -1;
        if (n == 0) {
            if (line->len == 0) return 0;
            while (line->len > 0 &&
                   (line->data[line->len - 1] == '\n' || line->data[line->len - 1] == '\r')) {
                line->data[--line->len] = '\0';
            }
            return 1;
        }
        c->rpos = 0;
        c->rlen = (size_t)n;
    }
}

static bool conn_read_exact(http_conn_t *c, void *dst, size_t len,
                            uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                            bool *out_timeout, bool *out_cancelled) {
    uint8_t *p = (uint8_t *)dst;
    size_t got = 0;
    while (got < len) {
        ssize_t n = conn_read_buf(c, p + got, len - got, deadline_ms, cancel_fn, cancel_ud,
                                  out_timeout, out_cancelled);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

static http_conn_t *pool_take(sb_http_t *http, bool https, const char *host, uint16_t port) {
    uint64_t now = sb_monotonic_ms();
    http_conn_t *picked = NULL;

    pthread_mutex_lock(&http->pool_mu);
    for (size_t i = http->pool_count; i > 0; i--) {
        size_t idx = i - 1;
        pool_entry_t *e = &http->pool[idx];
        bool expired = (now - e->idle_since_ms) >= HTTP_POOL_IDLE_TTL_MS;
        if (expired) {
            conn_close(e->conn);
            http->pool[idx] = http->pool[--http->pool_count];
            continue;
        }
        if (e->https == https && e->port == port && strcasecmp(e->host, host) == 0) {
            http_conn_t *cand = e->conn;
            http->pool[idx] = http->pool[--http->pool_count];
            if (conn_is_idle_alive(cand)) {
                picked = cand;
                break;
            }
            conn_close(cand);
        }
    }
    pthread_mutex_unlock(&http->pool_mu);
    return picked;
}

static void pool_put(sb_http_t *http, bool https, const char *host, uint16_t port,
                     http_conn_t *conn) {
    if (!conn) return;
    if (conn->rpos < conn->rlen || strlen(host) >= sizeof(http->pool[0].host)) {
        conn_close(conn);
        return;
    }

    uint64_t now = sb_monotonic_ms();
    pthread_mutex_lock(&http->pool_mu);

    size_t per_host = 0;
    for (size_t i = 0; i < http->pool_count; ) {
        if ((now - http->pool[i].idle_since_ms) >= HTTP_POOL_IDLE_TTL_MS) {
            conn_close(http->pool[i].conn);
            http->pool[i] = http->pool[--http->pool_count];
            continue;
        }
        if (http->pool[i].https == https && http->pool[i].port == port &&
            strcasecmp(http->pool[i].host, host) == 0) {
            per_host++;
        }
        i++;
    }

    if (http->pool_count >= HTTP_POOL_MAX_TOTAL || per_host >= HTTP_POOL_MAX_PER_HOST) {
        pthread_mutex_unlock(&http->pool_mu);
        conn_close(conn);
        return;
    }

    pool_entry_t *e = &http->pool[http->pool_count++];
    e->https = https;
    snprintf(e->host, sizeof(e->host), "%s", host);
    e->port = port;
    e->conn = conn;
    e->idle_since_ms = now;
    pthread_mutex_unlock(&http->pool_mu);
}

size_t sb_http_sweep_idle(sb_http_t *http) {
    if (!http) return 0;
    uint64_t now = sb_monotonic_ms();
    size_t closed = 0;

    pthread_mutex_lock(&http->pool_mu);
    for (size_t i = 0; i < http->pool_count; ) {
        if ((now - http->pool[i].idle_since_ms) >= HTTP_POOL_IDLE_TTL_MS ||
            !conn_is_idle_alive(http->pool[i].conn)) {
            conn_close(http->pool[i].conn);
            http->pool[i] = http->pool[--http->pool_count];
            closed++;
        } else {
            i++;
        }
    }
    bool pool_empty = (http->pool_count == 0);
    pthread_mutex_unlock(&http->pool_mu);

    if (pool_empty && http->tls) {
        (void)sb_tls_ctx_trim_idle(http->tls);
    }
    if (closed > 0) {
        sb_trim_heap();
    }
    return closed;
}

static int tcp_connect_addr(const struct sockaddr *addr, socklen_t len,
                            uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                            bool *out_timeout, bool *out_cancelled) {
    int fd = socket(addr->sa_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    int rc = connect(fd, addr, len);
    if (rc == 0) return fd;
    if (errno != EINPROGRESS) {
        close(fd);
        return -1;
    }

    if (wait_plain_fd(fd, POLLOUT, deadline_ms, cancel_fn, cancel_ud,
                      out_timeout, out_cancelled) != 0) {
        close(fd);
        return -1;
    }

    int err = 0;
    socklen_t elen = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static http_conn_t *http_connect(sb_http_t *http, bool https, const char *host, uint16_t port,
                                 uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                                 bool *out_timeout, bool *out_cancelled,
                                 char *err_buf, size_t err_cap) {
    uint64_t now = sb_monotonic_ms();
    uint64_t conn_dl = now + HTTP_CONNECT_TIMEOUT_MS;
    if (deadline_ms > 0 && deadline_ms < conn_dl) conn_dl = deadline_ms;

    uint32_t dns_ms = (conn_dl > now) ? (uint32_t)(conn_dl - now) : 1000U;
    sb_addr_list_t addrs;
    if (!sb_dns_resolve(http->dns, host, port, dns_ms, &addrs, err_buf, err_cap)) {
        return NULL;
    }

    int fd = -1;
    for (size_t i = 0; i < addrs.count; i++) {
        fd = tcp_connect_addr((const struct sockaddr *)&addrs.addrs[i], addrs.lens[i],
                              conn_dl, cancel_fn, cancel_ud, out_timeout, out_cancelled);
        if (fd >= 0) break;
        if ((out_timeout && *out_timeout) || (out_cancelled && *out_cancelled)) break;
    }
    if (fd < 0) {
        if (err_buf && err_cap > 0 && !err_buf[0]) {
            snprintf(err_buf, err_cap, "connect %.128s:%u failed", host, (unsigned)port);
        }
        return NULL;
    }

    http_conn_t *c = calloc(1, sizeof(*c));
    if (!c) {
        close(fd);
        return NULL;
    }
    if (https) {
        sb_tls_conn_t *tls = sb_tls_connect(http->tls, fd, host, conn_dl,
                                            cancel_fn, cancel_ud,
                                            out_timeout, out_cancelled, err_buf, err_cap);
        if (!tls) {
            close(fd);
            free(c);
            return NULL;
        }
        c->is_tls = true;
        c->fd = -1;
        c->tls = tls;
    } else {
        c->is_tls = false;
        c->fd = fd;
    }
    return c;
}

typedef struct {
    sb_http_hdr_t *items;
    size_t len;
    size_t cap;
} hdr_list_t;

static void hdr_list_free(hdr_list_t *h) {
    for (size_t i = 0; i < h->len; i++) {
        free(h->items[i].name);
        free(h->items[i].value);
    }
    free(h->items);
    h->items = NULL;
    h->len = h->cap = 0;
}

static bool hdr_list_push(hdr_list_t *h, const char *name, const char *val) {
    if (h->len == h->cap) {
        size_t nc = h->cap ? h->cap * 2 : 16;
        sb_http_hdr_t *p = realloc(h->items, nc * sizeof(*p));
        if (!p) return false;
        h->items = p;
        h->cap = nc;
    }
    char *k = xstrdup(name);
    char *v = xstrdup(val);
    if (!k || !v) {
        free(k);
        free(v);
        return false;
    }
    h->items[h->len].name = k;
    h->items[h->len].value = v;
    h->len++;
    return true;
}

static const char *hdr_find(const sb_http_hdr_t *hdrs, size_t n, const char *name) {
    for (size_t i = n; i > 0; i--) {
        if (strcasecmp(hdrs[i - 1].name, name) == 0) {
            return hdrs[i - 1].value;
        }
    }
    return NULL;
}

static bool hdr_has_token(const sb_http_hdr_t *hdrs, size_t n, const char *name,
                          const char *token) {
    size_t tlen = strlen(token);
    for (size_t i = 0; i < n; i++) {
        if (strcasecmp(hdrs[i].name, name) != 0) continue;
        const char *p = hdrs[i].value;
        while (*p) {
            while (*p && (*p == ',' || isspace((unsigned char)*p))) p++;
            const char *start = p;
            while (*p && *p != ',') p++;
            const char *end = p;
            while (end > start && isspace((unsigned char)end[-1])) end--;
            if ((size_t)(end - start) == tlen && strncasecmp(start, token, tlen) == 0) {
                return true;
            }
        }
    }
    return false;
}

static bool build_request_bytes(const sb_url_t *url, const char *method,
                                const hdr_list_t *hdrs, const void *body, size_t body_len,
                                bool accept_gzip, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!sb_buf_appendf(out, "%s %s HTTP/1.1\r\n", method, url->path_and_query)) return false;

    bool default_port = (url->https && url->port == 443) || (!url->https && url->port == 80);
    if (default_port) {
        if (!sb_buf_appendf(out, "Host: %s\r\n", url->host)) return false;
    } else {
        if (!sb_buf_appendf(out, "Host: %s:%u\r\n", url->host, (unsigned)url->port)) return false;
    }

    bool has_ae = false, has_conn = false, has_cl = false;
    for (size_t i = 0; i < hdrs->len; i++) {
        const char *k = hdrs->items[i].name;
        const char *v = hdrs->items[i].value;
        if (strcasecmp(k, "host") == 0) continue;
        if (strcasecmp(k, "accept-encoding") == 0) has_ae = true;
        else if (strcasecmp(k, "connection") == 0) has_conn = true;
        else if (strcasecmp(k, "content-length") == 0) has_cl = true;
        if (!sb_buf_appendf(out, "%s: %s\r\n", k, v)) return false;
    }
    if (accept_gzip && !has_ae) {
        if (!sb_buf_append_str(out, "Accept-Encoding: gzip\r\n")) return false;
    }
    if (!has_conn) {
        if (!sb_buf_append_str(out, "Connection: keep-alive\r\n")) return false;
    }
    if (strcmp(method, "POST") == 0 && !has_cl) {
        if (!sb_buf_appendf(out, "Content-Length: %zu\r\n", body_len)) return false;
    }
    if (!sb_buf_append_str(out, "\r\n")) return false;
    if (body && body_len > 0) {
        if (!sb_buf_append(out, body, body_len)) return false;
    }
    return true;
}

static bool write_and_read_head(http_conn_t *c, const void *req_data, size_t req_len,
                                uint64_t deadline_ms, sb_cancel_fn cancel_fn, void *cancel_ud,
                                uint16_t *out_status, hdr_list_t *out_hdrs,
                                bool *out_timeout, bool *out_cancelled,
                                char *err_buf, size_t err_cap) {
    if (conn_write_all(c, req_data, req_len, deadline_ms, cancel_fn, cancel_ud,
                       out_timeout, out_cancelled) < 0) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "HTTP write failed");
        return false;
    }

    sb_buf_t line;
    sb_buf_init(&line);

    for (;;) {
        hdr_list_free(out_hdrs);
        int r = conn_read_line(c, &line, deadline_ms, cancel_fn, cancel_ud,
                               out_timeout, out_cancelled);
        if (r <= 0 || line.len == 0) {
            sb_buf_free(&line);
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "unexpected EOF reading status");
            return false;
        }

        /* Parse "HTTP/1.x NNN ..." */
        const char *sp = strchr(line.data, ' ');
        if (!sp) {
            sb_buf_free(&line);
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "malformed HTTP status line");
            return false;
        }
        while (*sp == ' ') sp++;
        char *endp = NULL;
        unsigned long code = strtoul(sp, &endp, 10);
        if (endp == sp || code < 100 || code > 599) {
            sb_buf_free(&line);
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid HTTP status code");
            return false;
        }
        uint16_t status = (uint16_t)code;

        for (size_t i = 0; i < HTTP_MAX_HEADERS; i++) {
            int hr = conn_read_line(c, &line, deadline_ms, cancel_fn, cancel_ud,
                                    out_timeout, out_cancelled);
            if (hr < 0) {
                sb_buf_free(&line);
                hdr_list_free(out_hdrs);
                if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "error reading headers");
                return false;
            }
            if (hr == 0 || line.len == 0) break;

            char *colon = strchr(line.data, ':');
            if (!colon) continue;
            *colon = '\0';
            char *k = line.data;
            char *v = colon + 1;
            while (*k && isspace((unsigned char)*k)) k++;
            size_t klen = strlen(k);
            while (klen > 0 && isspace((unsigned char)k[klen - 1])) k[--klen] = '\0';
            for (size_t j = 0; j < klen; j++) k[j] = (char)tolower((unsigned char)k[j]);

            while (*v && isspace((unsigned char)*v)) v++;
            size_t vlen = strlen(v);
            while (vlen > 0 && isspace((unsigned char)v[vlen - 1])) v[--vlen] = '\0';

            if (!hdr_list_push(out_hdrs, k, v)) {
                sb_buf_free(&line);
                hdr_list_free(out_hdrs);
                return false;
            }
        }

        if (status >= 100 && status < 200) {
            continue;
        }
        *out_status = status;
        sb_buf_free(&line);
        return true;
    }
}

static void resolve_redirect(const sb_url_t *base, const char *location,
                             char *out, size_t out_cap) {
    while (*location && isspace((unsigned char)*location)) location++;
    if (strncmp(location, "https://", 8) == 0 || strncmp(location, "http://", 7) == 0) {
        snprintf(out, out_cap, "%s", location);
        return;
    }
    const char *scheme = base->https ? "https" : "http";
    if (strncmp(location, "//", 2) == 0) {
        snprintf(out, out_cap, "%s:%s", scheme, location);
        return;
    }
    char host_port[300];
    bool def_port = (base->https && base->port == 443) || (!base->https && base->port == 80);
    if (def_port) {
        snprintf(host_port, sizeof(host_port), "%s", base->host);
    } else {
        snprintf(host_port, sizeof(host_port), "%s:%u", base->host, (unsigned)base->port);
    }
    if (location[0] == '/') {
        snprintf(out, out_cap, "%s://%s%s", scheme, host_port, location);
        return;
    }
    /* Relative to directory of base path */
    char dir[2048];
    snprintf(dir, sizeof(dir), "%s", base->path_and_query);
    char *q = strchr(dir, '?');
    if (q) *q = '\0';
    char *slash = strrchr(dir, '/');
    if (slash) *slash = '\0';
    else dir[0] = '\0';
    snprintf(out, out_cap, "%s://%s%s/%s", scheme, host_port, dir, location);
}

static bool open_response(sb_http_t *http, const sb_http_req_t *req, bool accept_gzip,
                          uint64_t deadline_ms,
                          http_conn_t **out_conn, sb_url_t *out_url,
                          uint16_t *out_status, hdr_list_t *out_hdrs,
                          bool *out_timeout, bool *out_cancelled,
                          char *err_buf, size_t err_cap) {
    char cur_url[4096];
    snprintf(cur_url, sizeof(cur_url), "%s", req->url ? req->url : "");
    const char *method = (req->method && *req->method) ? req->method : "GET";
    const void *body = req->body;
    size_t body_len = req->body_len;

    hdr_list_t hdrs = { 0 };
    for (size_t i = 0; i < req->header_count; i++) {
        if (!hdr_list_push(&hdrs, req->headers[i].name, req->headers[i].value)) {
            hdr_list_free(&hdrs);
            return false;
        }
    }

    sb_buf_t req_bytes;
    sb_buf_init(&req_bytes);

    for (int redir = 0; redir <= HTTP_MAX_REDIRECTS; redir++) {
        sb_url_t parsed;
        if (!sb_url_parse(cur_url, &parsed, err_buf, err_cap)) {
            goto fail;
        }
        if (!build_request_bytes(&parsed, method, &hdrs, body, body_len, accept_gzip, &req_bytes)) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "OOM building HTTP request");
            goto fail;
        }

        http_conn_t *conn = NULL;
        uint16_t status = 0;
        bool got_head = false;

        /* Try idle pooled connections first. */
        while ((conn = pool_take(http, parsed.https, parsed.host, parsed.port)) != NULL) {
            bool to = false, ca = false;
            char tmp_err[64] = { 0 };
            if (write_and_read_head(conn, req_bytes.data, req_bytes.len, deadline_ms,
                                    req->cancel_fn, req->cancel_ud, &status, out_hdrs,
                                    &to, &ca, tmp_err, sizeof(tmp_err))) {
                got_head = true;
                break;
            }
            conn_close(conn);
            conn = NULL;
            if (ca) {
                if (out_cancelled) *out_cancelled = true;
                goto fail;
            }
            if (to) {
                if (out_timeout) *out_timeout = true;
                goto fail;
            }
        }

        if (!got_head) {
            conn = http_connect(http, parsed.https, parsed.host, parsed.port, deadline_ms,
                                req->cancel_fn, req->cancel_ud, out_timeout, out_cancelled,
                                err_buf, err_cap);
            if (!conn) goto fail;

            if (!write_and_read_head(conn, req_bytes.data, req_bytes.len, deadline_ms,
                                     req->cancel_fn, req->cancel_ud, &status, out_hdrs,
                                     out_timeout, out_cancelled, err_buf, err_cap)) {
                conn_close(conn);
                goto fail;
            }
        }

        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
            const char *loc = hdr_find(out_hdrs->items, out_hdrs->len, "location");
            if (loc && *loc) {
                char next_url[4096];
                resolve_redirect(&parsed, loc, next_url, sizeof(next_url));
                sb_url_t next_parsed;
                if (!sb_url_parse(next_url, &next_parsed, err_buf, err_cap)) {
                    conn_close(conn);
                    goto fail;
                }
                if (strcasecmp(next_parsed.host, parsed.host) != 0) {
                    /* Strip Cookie and Authorization on cross-host redirect. */
                    for (size_t i = 0; i < hdrs.len; ) {
                        if (strcasecmp(hdrs.items[i].name, "cookie") == 0 ||
                            strcasecmp(hdrs.items[i].name, "authorization") == 0) {
                            free(hdrs.items[i].name);
                            free(hdrs.items[i].value);
                            hdrs.items[i] = hdrs.items[--hdrs.len];
                        } else {
                            i++;
                        }
                    }
                }
                if (status == 301 || status == 302 || status == 303) {
                    method = "GET";
                    body = NULL;
                    body_len = 0;
                }
                conn_close(conn);
                hdr_list_free(out_hdrs);
                snprintf(cur_url, sizeof(cur_url), "%s", next_url);
                continue;
            }
        }

        *out_conn = conn;
        *out_url = parsed;
        *out_status = status;
        sb_buf_free(&req_bytes);
        hdr_list_free(&hdrs);
        return true;
    }

    if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "too many redirects");
fail:
    sb_buf_free(&req_bytes);
    hdr_list_free(&hdrs);
    hdr_list_free(out_hdrs);
    return false;
}

typedef enum {
    FRAMING_EMPTY,
    FRAMING_CHUNKED,
    FRAMING_CONTENT_LENGTH,
    FRAMING_UNTIL_EOF
} framing_t;

static framing_t detect_framing(const char *method, uint16_t status,
                                const sb_http_hdr_t *hdrs, size_t n, uint64_t *out_cl) {
    *out_cl = 0;
    if ((method && strcmp(method, "HEAD") == 0) || status == 204 || status == 304) {
        return FRAMING_EMPTY;
    }
    if (hdr_has_token(hdrs, n, "transfer-encoding", "chunked")) {
        return FRAMING_CHUNKED;
    }
    const char *cl = hdr_find(hdrs, n, "content-length");
    if (cl && *cl) {
        char *endp = NULL;
        unsigned long long v = strtoull(cl, &endp, 10);
        if (endp != cl) {
            *out_cl = (uint64_t)v;
            return FRAMING_CONTENT_LENGTH;
        }
    }
    return FRAMING_UNTIL_EOF;
}

typedef bool (*sink_write_fn)(void *ud, const uint8_t *data, size_t len);

static bool sink_buf_write(void *ud, const uint8_t *data, size_t len) {
    return sb_buf_append((sb_buf_t *)ud, data, len);
}

static bool sink_file_write(void *ud, const uint8_t *data, size_t len) {
    FILE *f = (FILE *)ud;
    return fwrite(data, 1, len, f) == len;
}

static bool read_body_stream(http_conn_t *c, framing_t framing, uint64_t cl,
                             uint64_t max_bytes, uint64_t deadline_ms,
                             sb_cancel_fn cancel_fn, void *cancel_ud,
                             sink_write_fn sink, void *sink_ud,
                             uint64_t *out_written, bool *out_reusable,
                             bool *out_timeout, bool *out_cancelled,
                             bool *out_limit, char *err_buf, size_t err_cap) {
    *out_written = 0;
    *out_reusable = false;
    uint8_t scratch[16384];

    if (framing == FRAMING_EMPTY) {
        *out_reusable = true;
        return true;
    }

    if (framing == FRAMING_CONTENT_LENGTH) {
        if (max_bytes > 0 && cl > max_bytes) {
            if (out_limit) *out_limit = true;
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "response exceeds size limit");
            return false;
        }
        uint64_t rem = cl;
        while (rem > 0) {
            size_t want = rem < sizeof(scratch) ? (size_t)rem : sizeof(scratch);
            ssize_t n = conn_read_buf(c, scratch, want, deadline_ms, cancel_fn, cancel_ud,
                                      out_timeout, out_cancelled);
            if (n < 0) return false;
            if (n == 0) {
                if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "unexpected EOF in body");
                return false;
            }
            if (!sink(sink_ud, scratch, (size_t)n)) {
                if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "body sink write failed");
                return false;
            }
            *out_written += (uint64_t)n;
            rem -= (uint64_t)n;
        }
        *out_reusable = true;
        return true;
    }

    if (framing == FRAMING_CHUNKED) {
        sb_buf_t line;
        sb_buf_init(&line);
        for (;;) {
            int lr = conn_read_line(c, &line, deadline_ms, cancel_fn, cancel_ud,
                                    out_timeout, out_cancelled);
            if (lr <= 0) {
                sb_buf_free(&line);
                if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "EOF reading chunk size");
                return false;
            }
            char *semi = strchr(line.data, ';');
            if (semi) *semi = '\0';
            char *endp = NULL;
            unsigned long long chunk_rem = strtoull(line.data, &endp, 16);
            if (endp == line.data) {
                sb_buf_free(&line);
                if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "bad chunk size");
                return false;
            }
            if (chunk_rem == 0) {
                /* Drain trailers until blank line. */
                for (int t = 0; t < 64; t++) {
                    int tr = conn_read_line(c, &line, deadline_ms, cancel_fn, cancel_ud,
                                            out_timeout, out_cancelled);
                    if (tr <= 0 || line.len == 0) break;
                }
                sb_buf_free(&line);
                *out_reusable = true;
                return true;
            }
            while (chunk_rem > 0) {
                size_t want = chunk_rem < sizeof(scratch) ? (size_t)chunk_rem : sizeof(scratch);
                ssize_t n = conn_read_buf(c, scratch, want, deadline_ms, cancel_fn, cancel_ud,
                                          out_timeout, out_cancelled);
                if (n <= 0) {
                    sb_buf_free(&line);
                    if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "unexpected EOF in chunk");
                    return false;
                }
                if (max_bytes > 0 && (*out_written + (uint64_t)n) > max_bytes) {
                    sb_buf_free(&line);
                    if (out_limit) *out_limit = true;
                    if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "response exceeds size limit");
                    return false;
                }
                if (!sink(sink_ud, scratch, (size_t)n)) {
                    sb_buf_free(&line);
                    return false;
                }
                *out_written += (uint64_t)n;
                chunk_rem -= (uint64_t)n;
            }
            uint8_t crlf[2];
            if (!conn_read_exact(c, crlf, 2, deadline_ms, cancel_fn, cancel_ud,
                                 out_timeout, out_cancelled)) {
                sb_buf_free(&line);
                if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "missing chunk CRLF");
                return false;
            }
        }
    }

    /* FRAMING_UNTIL_EOF */
    for (;;) {
        ssize_t n = conn_read_buf(c, scratch, sizeof(scratch), deadline_ms, cancel_fn, cancel_ud,
                                  out_timeout, out_cancelled);
        if (n < 0) return false;
        if (n == 0) break;
        if (max_bytes > 0 && (*out_written + (uint64_t)n) > max_bytes) {
            if (out_limit) *out_limit = true;
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "response exceeds size limit");
            return false;
        }
        if (!sink(sink_ud, scratch, (size_t)n)) return false;
        *out_written += (uint64_t)n;
    }
    *out_reusable = false;
    return true;
}

bool sb_gzip_decompress(const uint8_t *src, size_t src_len, size_t max_bytes,
                        sb_buf_t *out, bool *limit_exceeded) {
    if (limit_exceeded) *limit_exceeded = false;
    sb_buf_clear(out);
    if (!src || src_len < 18) return false;
    if (src[0] != 0x1F || src[1] != 0x8B || src[2] != 8) return false;

    uint8_t flg = src[3];
    size_t pos = 10;
    if (flg & 4) { /* FEXTRA */
        if (pos + 2 > src_len) return false;
        size_t xlen = (size_t)src[pos] | ((size_t)src[pos + 1] << 8);
        pos += 2 + xlen;
    }
    if (flg & 8) { /* FNAME */
        while (pos < src_len && src[pos] != 0) pos++;
        pos++;
    }
    if (flg & 16) { /* FCOMMENT */
        while (pos < src_len && src[pos] != 0) pos++;
        pos++;
    }
    if (flg & 2) { /* FHCRC */
        pos += 2;
    }
    if (pos + 8 > src_len) return false;

    const uint8_t *comp = src + pos;
    size_t comp_len = src_len - pos - 8;

    tinfl_decompressor *decomp = malloc(sizeof(*decomp));
    uint8_t *dict = malloc(TINFL_LZ_DICT_SIZE);
    if (!decomp || !dict) {
        free(decomp);
        free(dict);
        return false;
    }
    tinfl_init(decomp);

    size_t in_pos = 0;
    size_t dict_ofs = 0;
    bool ok = false;

    for (;;) {
        size_t in_bytes = comp_len - in_pos;
        size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_ofs;
        int flags = 0;
        tinfl_status st = tinfl_decompress(decomp, comp + in_pos, &in_bytes,
                                           dict, dict + dict_ofs, &out_bytes, flags);
        in_pos += in_bytes;
        if (out_bytes > 0) {
            if (max_bytes > 0 && out->len + out_bytes > max_bytes) {
                if (limit_exceeded) *limit_exceeded = true;
                break;
            }
            if (!sb_buf_append(out, dict + dict_ofs, out_bytes)) break;
            dict_ofs = (dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
        }
        if (st == TINFL_STATUS_DONE) {
            ok = true;
            break;
        }
        if (st < 0) {
            break;
        }
        if (in_bytes == 0 && out_bytes == 0) {
            break;
        }
    }

    free(dict);
    free(decomp);
    return ok;
}

sb_http_t *sb_http_new(void) {
    sb_http_t *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->dns = sb_dns_new();
    h->tls = sb_tls_ctx_new();
    pthread_mutex_init(&h->pool_mu, NULL);
    if (!h->dns || !h->tls) {
        sb_http_free(h);
        return NULL;
    }
    return h;
}

void sb_http_free(sb_http_t *http) {
    if (!http) return;
    pthread_mutex_lock(&http->pool_mu);
    for (size_t i = 0; i < http->pool_count; i++) {
        conn_close(http->pool[i].conn);
    }
    http->pool_count = 0;
    pthread_mutex_unlock(&http->pool_mu);
    pthread_mutex_destroy(&http->pool_mu);
    sb_tls_ctx_free(http->tls);
    sb_dns_free(http->dns);
    free(http);
}

void sb_http_resp_free(sb_http_resp_t *resp) {
    if (!resp) return;
    for (size_t i = 0; i < resp->header_count; i++) {
        free(resp->headers[i].name);
        free(resp->headers[i].value);
    }
    free(resp->headers);
    resp->headers = NULL;
    resp->header_count = 0;
    sb_buf_free(&resp->body);
}

const char *sb_http_resp_header(const sb_http_resp_t *resp, const char *name) {
    if (!resp || !name) return NULL;
    return hdr_find(resp->headers, resp->header_count, name);
}

bool sb_http_resp_content_length(const sb_http_resp_t *resp, uint64_t *out) {
    const char *v = sb_http_resp_header(resp, "content-length");
    if (!v || !*v) return false;
    char *endp = NULL;
    unsigned long long n = strtoull(v, &endp, 10);
    if (endp == v) return false;
    if (out) *out = (uint64_t)n;
    return true;
}

bool sb_http_resp_is_success(const sb_http_resp_t *resp) {
    return resp && resp->ok && resp->status >= 200 && resp->status < 300;
}

bool sb_http_send(sb_http_t *http, const sb_http_req_t *req, sb_http_resp_t *resp) {
    memset(resp, 0, sizeof(*resp));
    sb_buf_init(&resp->body);
    if (!http || !req || !req->url) {
        snprintf(resp->error, sizeof(resp->error), "invalid http request");
        return false;
    }

    uint32_t timeout_ms = req->timeout_ms > 0 ? req->timeout_ms : 20000U;
    uint64_t deadline_ms = sb_monotonic_ms() + timeout_ms;

    http_conn_t *conn = NULL;
    sb_url_t final_url;
    uint16_t status = 0;
    hdr_list_t hdrs = { 0 };

    if (!open_response(http, req, req->accept_gzip, deadline_ms,
                       &conn, &final_url, &status, &hdrs,
                       &resp->timeout, &resp->cancelled,
                       resp->error, sizeof(resp->error))) {
        return false;
    }

    uint64_t cl = 0;
    framing_t framing = detect_framing(req->method, status, hdrs.items, hdrs.len, &cl);
    sb_buf_t raw_body;
    sb_buf_init(&raw_body);
    uint64_t written = 0;
    bool reusable = false;

    bool body_ok = read_body_stream(conn, framing, cl, req->max_bytes, deadline_ms,
                                    req->cancel_fn, req->cancel_ud,
                                    sink_buf_write, &raw_body,
                                    &written, &reusable,
                                    &resp->timeout, &resp->cancelled, &resp->limit_exceeded,
                                    resp->error, sizeof(resp->error));

    if (body_ok && reusable && !hdr_has_token(hdrs.items, hdrs.len, "connection", "close")) {
        pool_put(http, final_url.https, final_url.host, final_url.port, conn);
    } else {
        conn_close(conn);
    }

    if (!body_ok) {
        sb_buf_free(&raw_body);
        hdr_list_free(&hdrs);
        return false;
    }

    if (raw_body.len > 0 && hdr_has_token(hdrs.items, hdrs.len, "content-encoding", "gzip")) {
        bool lim = false;
        if (!sb_gzip_decompress((const uint8_t *)raw_body.data, raw_body.len,
                                req->max_bytes, &resp->body, &lim)) {
            sb_buf_free(&raw_body);
            hdr_list_free(&hdrs);
            resp->limit_exceeded = lim;
            snprintf(resp->error, sizeof(resp->error),
                     lim ? "gzip output exceeds size limit" : "gzip decode failed");
            return false;
        }
        sb_buf_free(&raw_body);
    } else {
        resp->body = raw_body;
    }

    resp->status = status;
    resp->headers = hdrs.items;
    resp->header_count = hdrs.len;
    resp->ok = true;
    return true;
}

bool sb_http_download_to_file(sb_http_t *http, const sb_http_req_t *req,
                              const char *path, uint64_t max_bytes,
                              sb_http_download_t *out) {
    memset(out, 0, sizeof(*out));
    if (!http || !req || !req->url || !path) {
        snprintf(out->error, sizeof(out->error), "invalid download arguments");
        return false;
    }
    if (req->cancel_fn && req->cancel_fn(req->cancel_ud)) {
        out->cancelled = true;
        snprintf(out->error, sizeof(out->error), "cancelled");
        return false;
    }

    uint32_t timeout_ms = req->timeout_ms > 0 ? req->timeout_ms : 60000U;
    uint64_t deadline_ms = sb_monotonic_ms() + timeout_ms;

    http_conn_t *conn = NULL;
    sb_url_t final_url;
    uint16_t status = 0;
    hdr_list_t hdrs = { 0 };

    if (!open_response(http, req, false, deadline_ms,
                       &conn, &final_url, &status, &hdrs,
                       &out->timeout, &out->cancelled,
                       out->error, sizeof(out->error))) {
        return false;
    }

    out->status = status;
    const char *cl_str = hdr_find(hdrs.items, hdrs.len, "content-length");
    if (cl_str && *cl_str) {
        char *endp = NULL;
        unsigned long long v = strtoull(cl_str, &endp, 10);
        if (endp != cl_str) {
            out->has_content_length = true;
            out->content_length = (uint64_t)v;
        }
    }

    if (status < 200 || status >= 300) {
        conn_close(conn);
        hdr_list_free(&hdrs);
        out->ok = true;
        return true;
    }
    if (max_bytes > 0 && out->has_content_length && out->content_length > max_bytes) {
        conn_close(conn);
        hdr_list_free(&hdrs);
        out->limit_exceeded = true;
        snprintf(out->error, sizeof(out->error), "download exceeds size limit");
        return false;
    }

    FILE *f = fopen(path, "wb");
    if (!f) {
        conn_close(conn);
        hdr_list_free(&hdrs);
        snprintf(out->error, sizeof(out->error), "create file failed: %s", strerror(errno));
        return false;
    }

    uint64_t cl = 0;
    framing_t framing = detect_framing(req->method, status, hdrs.items, hdrs.len, &cl);
    bool reusable = false;
    bool ok = read_body_stream(conn, framing, cl, max_bytes, deadline_ms,
                               req->cancel_fn, req->cancel_ud,
                               sink_file_write, f,
                               &out->written, &reusable,
                               &out->timeout, &out->cancelled, &out->limit_exceeded,
                               out->error, sizeof(out->error));

    if (fflush(f) != 0) ok = false;
    fclose(f);

    if (ok && reusable && !hdr_has_token(hdrs.items, hdrs.len, "connection", "close")) {
        pool_put(http, final_url.https, final_url.host, final_url.port, conn);
    } else {
        conn_close(conn);
    }
    hdr_list_free(&hdrs);
    out->ok = ok;
    return ok;
}

bool sb_url_parse(const char *raw, sb_url_t *out, char *err_buf, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    if (!raw) return false;

    const char *rest = NULL;
    if (strncmp(raw, "https://", 8) == 0) {
        out->https = true;
        rest = raw + 8;
    } else if (strncmp(raw, "http://", 7) == 0) {
        out->https = false;
        rest = raw + 7;
    } else {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "unsupported URL scheme");
        return false;
    }

    const char *hash = strchr(rest, '#');
    size_t rest_len = hash ? (size_t)(hash - rest) : strlen(rest);

    size_t auth_len = rest_len;
    for (size_t i = 0; i < rest_len; i++) {
        if (rest[i] == '/' || rest[i] == '?') {
            auth_len = i;
            break;
        }
    }
    if (auth_len == 0 || auth_len >= 280) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid URL authority");
        return false;
    }

    char auth[280];
    memcpy(auth, rest, auth_len);
    auth[auth_len] = '\0';
    if (strchr(auth, '@')) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "userinfo not allowed in URL");
        return false;
    }
    for (size_t i = 0; i < auth_len; i++) {
        unsigned char ch = (unsigned char)auth[i];
        if (isspace(ch) || ch < 0x20 || ch == 0x7F) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "invalid char in URL authority");
            return false;
        }
    }

    uint16_t def_port = out->https ? 443 : 80;
    if (auth[0] == '[') {
        char *rb = strchr(auth + 1, ']');
        if (!rb) {
            if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "unclosed IPv6 host");
            return false;
        }
        size_t hlen = (size_t)(rb - (auth + 1));
        if (hlen == 0 || hlen >= sizeof(out->host)) return false;
        memcpy(out->host, auth + 1, hlen);
        out->host[hlen] = '\0';
        if (rb[1] == '\0') {
            out->port = def_port;
        } else if (rb[1] == ':') {
            char *endp = NULL;
            unsigned long p = strtoul(rb + 2, &endp, 10);
            if (endp == rb + 2 || *endp != '\0' || p == 0 || p > 65535) return false;
            out->port = (uint16_t)p;
        } else {
            return false;
        }
    } else {
        char *colon = strrchr(auth, ':');
        if (colon) {
            *colon = '\0';
            char *endp = NULL;
            unsigned long p = strtoul(colon + 1, &endp, 10);
            if (endp == colon + 1 || *endp != '\0' || p == 0 || p > 65535) return false;
            out->port = (uint16_t)p;
        } else {
            out->port = def_port;
        }
        size_t hlen = strlen(auth);
        if (hlen == 0 || hlen >= sizeof(out->host)) return false;
        memcpy(out->host, auth, hlen + 1);
    }

    size_t tail_len = rest_len - auth_len;
    if (tail_len == 0) {
        snprintf(out->path_and_query, sizeof(out->path_and_query), "/");
    } else if (rest[auth_len] == '?') {
        if (tail_len + 2 > sizeof(out->path_and_query)) return false;
        out->path_and_query[0] = '/';
        memcpy(out->path_and_query + 1, rest + auth_len, tail_len);
        out->path_and_query[tail_len + 1] = '\0';
    } else {
        if (tail_len + 1 > sizeof(out->path_and_query)) return false;
        memcpy(out->path_and_query, rest + auth_len, tail_len);
        out->path_and_query[tail_len] = '\0';
    }
    return true;
}

bool sb_url_extract_https_host(const char *raw, char *host_out, size_t host_cap) {
    sb_url_t u;
    if (!sb_url_parse(raw, &u, NULL, 0) || !u.https) return false;
    if (strlen(u.host) + 1 > host_cap) return false;
    snprintf(host_out, host_cap, "%s", u.host);
    return true;
}

bool sb_url_percent_encode_unreserved(const char *input, sb_buf_t *out) {
    static const char HEX[] = "0123456789ABCDEF";
    sb_buf_clear(out);
    if (!input) return true;
    for (const unsigned char *p = (const unsigned char *)input; *p; p++) {
        unsigned char b = *p;
        if (isalnum(b) || b == '-' || b == '.' || b == '_' || b == '~') {
            if (!sb_buf_append_ch(out, (char)b)) return false;
        } else {
            char enc[3] = { '%', HEX[b >> 4], HEX[b & 0x0F] };
            if (!sb_buf_append(out, enc, 3)) return false;
        }
    }
    return true;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool is_valid_utf8(const uint8_t *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = s[i];
        if (c < 0x80) {
            i++;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80) return false;
            uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | (s[i + 1] & 0x3F);
            if (cp < 0x80) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80) return false;
            uint32_t cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80) return false;
            uint32_t cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3F) << 12) | ((uint32_t)(s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

bool sb_url_percent_decode_utf8(const char *input, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!input) return true;
    size_t len = strlen(input);
    for (size_t i = 0; i < len; ) {
        if (input[i] == '%' && i + 2 < len) {
            int hi = hex_val(input[i + 1]);
            int lo = hex_val(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                char b = (char)((hi << 4) | lo);
                if (!sb_buf_append_ch(out, b)) return false;
                i += 3;
                continue;
            }
        }
        if (!sb_buf_append_ch(out, input[i])) return false;
        i++;
    }
    if (out->len > 0 && !is_valid_utf8((const uint8_t *)out->data, out->len)) {
        sb_buf_clear(out);
        return false;
    }
    return true;
}
