#include "audio/source.h"

#include "core/log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HTTP_RANGE_CHUNK_BYTES (128ULL * 1024ULL)

struct sb_cancel_tok {
    _Atomic uint32_t refs;
    atomic_bool cancelled;
};

void sb_track_err_clear(sb_track_err_t *e) {
    if (!e) return;
    e->kind = SB_TRACK_OK;
    e->message[0] = '\0';
}

void sb_track_err_set(sb_track_err_t *e, sb_track_err_kind_t kind, const char *fmt, ...) {
    if (!e) return;
    e->kind = kind;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->message, sizeof(e->message), fmt, ap);
    va_end(ap);
}

sb_cancel_tok_t *sb_cancel_new(void) {
    sb_cancel_tok_t *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    atomic_init(&t->refs, 1);
    atomic_init(&t->cancelled, false);
    return t;
}

sb_cancel_tok_t *sb_cancel_ref(sb_cancel_tok_t *tok) {
    if (!tok) return NULL;
    atomic_fetch_add_explicit(&tok->refs, 1, memory_order_relaxed);
    return tok;
}

void sb_cancel_unref(sb_cancel_tok_t *tok) {
    if (!tok) return;
    if (atomic_fetch_sub_explicit(&tok->refs, 1, memory_order_acq_rel) == 1) {
        free(tok);
    }
}

void sb_cancel_trigger(sb_cancel_tok_t *tok) {
    if (!tok) return;
    atomic_store_explicit(&tok->cancelled, true, memory_order_release);
}

bool sb_cancel_is_set(const sb_cancel_tok_t *tok) {
    if (!tok) return false;
    return atomic_load_explicit(&tok->cancelled, memory_order_acquire);
}

static bool cancel_cb_adapter(void *ud) {
    return sb_cancel_is_set((const sb_cancel_tok_t *)ud);
}

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

/* ---------- Memory Source ---------- */

typedef struct {
    sb_source_t base;
    uint8_t *data;
    size_t len;
    size_t pos;
} mem_source_t;

static ssize_t mem_read(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err) {
    (void)err;
    mem_source_t *m = (mem_source_t *)s;
    if (m->pos >= m->len) return 0;
    size_t avail = m->len - m->pos;
    size_t n = len < avail ? len : avail;
    memcpy(dst, m->data + m->pos, n);
    m->pos += n;
    return (ssize_t)n;
}

static bool mem_seek(sb_source_t *s, int64_t offset, sb_seek_whence_t whence,
                     uint64_t *new_pos, sb_track_err_t *err) {
    (void)err;
    mem_source_t *m = (mem_source_t *)s;
    int64_t base = 0;
    if (whence == SB_SEEK_CUR) base = (int64_t)m->pos;
    else if (whence == SB_SEEK_END) base = (int64_t)m->len;
    int64_t next = base + offset;
    if (next < 0) next = 0;
    m->pos = (size_t)next;
    if (new_pos) *new_pos = (uint64_t)m->pos;
    return true;
}

static uint64_t mem_pos(sb_source_t *s) {
    return ((mem_source_t *)s)->pos;
}

static void mem_close(sb_source_t *s) {
    mem_source_t *m = (mem_source_t *)s;
    free(m->data);
    free(m);
}

sb_source_t *sb_source_open_mem(const uint8_t *data, size_t len) {
    mem_source_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    if (len > 0) {
        m->data = malloc(len);
        if (!m->data) { free(m); return NULL; }
        memcpy(m->data, data, len);
    }
    m->len = len;
    m->base.read_fn = mem_read;
    m->base.seek_fn = mem_seek;
    m->base.pos_fn = mem_pos;
    m->base.close_fn = mem_close;
    return &m->base;
}

/* ---------- File Source ---------- */

typedef struct {
    sb_source_t base;
    FILE *fp;
    uint64_t pos;
    uint64_t len;
} file_source_t;

static ssize_t file_read(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err) {
    file_source_t *f = (file_source_t *)s;
    size_t n = fread(dst, 1, len, f->fp);
    if (n > 0) {
        f->pos += n;
        return (ssize_t)n;
    }
    if (feof(f->fp)) return 0;
    sb_track_err_set(err, SB_TRACK_FAILED, "file read error: %s", strerror(errno));
    return -1;
}

static bool file_seek(sb_source_t *s, int64_t offset, sb_seek_whence_t whence,
                      uint64_t *new_pos, sb_track_err_t *err) {
    file_source_t *f = (file_source_t *)s;
    int w = SEEK_SET;
    if (whence == SB_SEEK_CUR) w = SEEK_CUR;
    else if (whence == SB_SEEK_END) w = SEEK_END;
    if (fseeko(f->fp, (off_t)offset, w) != 0) {
        sb_track_err_set(err, SB_TRACK_FAILED, "file seek error: %s", strerror(errno));
        return false;
    }
    off_t p = ftello(f->fp);
    f->pos = p > 0 ? (uint64_t)p : 0;
    if (new_pos) *new_pos = f->pos;
    return true;
}

static uint64_t file_pos(sb_source_t *s) {
    return ((file_source_t *)s)->pos;
}

static void file_close(sb_source_t *s) {
    file_source_t *f = (file_source_t *)s;
    if (f->fp) fclose(f->fp);
    free(f);
}

sb_source_t *sb_source_open_file(const char *path, sb_track_err_t *err) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        sb_track_err_set(err, SB_TRACK_FAILED, "open offline file: %s", strerror(errno));
        return NULL;
    }
    (void)setvbuf(fp, NULL, _IOFBF, 64 * 1024);
    file_source_t *f = calloc(1, sizeof(*f));
    if (!f) {
        fclose(fp);
        return NULL;
    }
    f->fp = fp;
    if (fseeko(fp, 0, SEEK_END) == 0) {
        off_t sz = ftello(fp);
        f->len = sz > 0 ? (uint64_t)sz : 0;
        (void)fseeko(fp, 0, SEEK_SET);
    }
    f->base.read_fn = file_read;
    f->base.seek_fn = file_seek;
    f->base.pos_fn = file_pos;
    f->base.close_fn = file_close;
    return &f->base;
}

/* ---------- HTTP Range Source ---------- */

typedef struct {
    sb_source_t base;
    sb_http_t *http;
    char *url;
    char *user_agent;
    sb_cancel_tok_t *cancel;
    uint64_t pos;
    bool has_total;
    uint64_t total_len;
    sb_buf_t buf;
    uint64_t buf_start;
} http_source_t;

static bool parse_content_range_total(const char *hdr, uint64_t *out) {
    if (!hdr) return false;
    const char *slash = strrchr(hdr, '/');
    if (!slash || slash[1] == '\0' || slash[1] == '*') return false;
    char *endp = NULL;
    unsigned long long v = strtoull(slash + 1, &endp, 10);
    if (endp == slash + 1) return false;
    *out = (uint64_t)v;
    return true;
}

static bool http_fetch_chunk(http_source_t *h, uint64_t offset, sb_track_err_t *err) {
    if (sb_cancel_is_set(h->cancel)) {
        sb_track_err_set(err, SB_TRACK_CANCELLED, "cancelled");
        return false;
    }
    if (h->has_total && offset >= h->total_len) {
        sb_buf_clear(&h->buf);
        h->buf_start = offset;
        return true;
    }

    uint64_t end = offset + HTTP_RANGE_CHUNK_BYTES - 1;
    if (h->has_total && h->total_len > 0 && end >= h->total_len) {
        end = h->total_len - 1;
    }

    char range_hdr[64];
    snprintf(range_hdr, sizeof(range_hdr), "bytes=%llu-%llu",
             (unsigned long long)offset, (unsigned long long)end);

    sb_track_err_t last_err;
    sb_track_err_clear(&last_err);

    for (int attempt = 0; attempt < 3; attempt++) {
        if (sb_cancel_is_set(h->cancel)) {
            sb_track_err_set(err, SB_TRACK_CANCELLED, "cancelled");
            return false;
        }

        sb_http_hdr_t hdrs[2] = {
            { .name = "User-Agent", .value = h->user_agent ? h->user_agent : (char *)"" },
            { .name = "Range", .value = range_hdr },
        };
        sb_http_req_t req = {
            .method = "GET",
            .url = h->url,
            .headers = hdrs,
            .header_count = 2,
            .timeout_ms = 20000U,
            .accept_gzip = false,
            .cancel_fn = h->cancel ? cancel_cb_adapter : NULL,
            .cancel_ud = h->cancel,
        };

        sb_http_resp_t resp;
        bool ok = sb_http_send(h->http, &req, &resp);
        if (!ok) {
            if (resp.cancelled) {
                sb_http_resp_free(&resp);
                sb_track_err_set(err, SB_TRACK_CANCELLED, "cancelled");
                return false;
            }
            sb_track_err_set(&last_err, SB_TRACK_FAILED, "range fetch: %s", resp.error);
            sb_http_resp_free(&resp);
        } else if (resp.status == 416) {
            sb_http_resp_free(&resp);
            sb_buf_clear(&h->buf);
            h->buf_start = offset;
            return true;
        } else if (resp.status == 403 || resp.status == 410) {
            uint16_t st = resp.status;
            sb_http_resp_free(&resp);
            SB_WARN("audio", "HTTP range fetch rejected (expired stream URL): HTTP %u", (unsigned)st);
            sb_track_err_set(err, SB_TRACK_EXPIRED, "HTTP %u", (unsigned)st);
            return false;
        } else if (!sb_http_resp_is_success(&resp)) {
            sb_track_err_set(&last_err, SB_TRACK_FAILED, "HTTP %u", (unsigned)resp.status);
            sb_http_resp_free(&resp);
        } else {
            uint64_t total = 0;
            if (parse_content_range_total(sb_http_resp_header(&resp, "content-range"), &total)) {
                h->has_total = true;
                h->total_len = total;
            } else if (resp.status == 200 && sb_http_resp_content_length(&resp, &total)) {
                h->has_total = true;
                h->total_len = total;
            }
            sb_buf_free(&h->buf);
            h->buf = resp.body;
            sb_buf_init(&resp.body);
            h->buf_start = offset;
            sb_http_resp_free(&resp);
            return true;
        }

        if (attempt < 2) {
            unsigned ms = (unsigned)(120 * (attempt + 1));
            for (unsigned t = 0; t < ms; t += 20) {
                if (sb_cancel_is_set(h->cancel)) {
                    sb_track_err_set(err, SB_TRACK_CANCELLED, "cancelled");
                    return false;
                }
                usleep(20000);
            }
        }
    }

    if (err) *err = last_err;
    return false;
}

static ssize_t http_read(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err) {
    http_source_t *h = (http_source_t *)s;
    if (len == 0) return 0;
    if (sb_cancel_is_set(h->cancel)) {
        sb_track_err_set(err, SB_TRACK_CANCELLED, "cancelled");
        return -1;
    }

    uint64_t buf_end = h->buf_start + h->buf.len;
    if (h->pos < h->buf_start || h->pos >= buf_end) {
        if (!http_fetch_chunk(h, h->pos, err)) return -1;
    }
    if (h->buf.len == 0) return 0;

    size_t rel = (size_t)(h->pos - h->buf_start);
    if (rel >= h->buf.len) return 0;
    size_t avail = h->buf.len - rel;
    size_t n = len < avail ? len : avail;
    memcpy(dst, h->buf.data + rel, n);
    h->pos += n;
    return (ssize_t)n;
}

static bool http_seek(sb_source_t *s, int64_t offset, sb_seek_whence_t whence,
                      uint64_t *new_pos, sb_track_err_t *err) {
    http_source_t *h = (http_source_t *)s;
    int64_t base = 0;
    if (whence == SB_SEEK_CUR) {
        base = (int64_t)h->pos;
    } else if (whence == SB_SEEK_END) {
        if (!h->has_total) {
            sb_track_err_set(err, SB_TRACK_FAILED, "unknown stream length");
            return false;
        }
        base = (int64_t)h->total_len;
    }
    int64_t next = base + offset;
    if (next < 0) next = 0;
    h->pos = (uint64_t)next;
    if (new_pos) *new_pos = h->pos;
    return true;
}

static uint64_t http_pos(sb_source_t *s) {
    return ((http_source_t *)s)->pos;
}

static void http_close(sb_source_t *s) {
    http_source_t *h = (http_source_t *)s;
    sb_buf_free(&h->buf);
    free(h->url);
    free(h->user_agent);
    sb_cancel_unref(h->cancel);
    free(h);
}

sb_source_t *sb_source_open_http(sb_http_t *http, const char *url, const char *user_agent,
                                 sb_cancel_tok_t *cancel, sb_track_err_t *err) {
    http_source_t *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->http = http;
    h->url = xstrdup(url ? url : "");
    h->user_agent = xstrdup(user_agent ? user_agent : "");
    h->cancel = sb_cancel_ref(cancel);
    sb_buf_init(&h->buf);
    h->base.read_fn = http_read;
    h->base.seek_fn = http_seek;
    h->base.pos_fn = http_pos;
    h->base.close_fn = http_close;

    if (!http_fetch_chunk(h, 0, err)) {
        http_close(&h->base);
        return NULL;
    }
    return &h->base;
}

/* ---------- Common Source Wrappers ---------- */

void sb_source_close(sb_source_t *s) {
    if (s && s->close_fn) s->close_fn(s);
}

ssize_t sb_source_read(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err) {
    return s->read_fn(s, dst, len, err);
}

bool sb_source_read_exact(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = s->read_fn(s, dst + got, len - got, err);
        if (n < 0) return false;
        if (n == 0) {
            sb_track_err_set(err, SB_TRACK_EOF, "unexpected EOF");
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

int sb_source_read_exact_opt(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = s->read_fn(s, dst + got, len - got, err);
        if (n < 0) return -1;
        if (n == 0) {
            if (got == 0) return 0;
            sb_track_err_set(err, SB_TRACK_EOF, "truncated read");
            return -1;
        }
        got += (size_t)n;
    }
    return 1;
}

bool sb_source_seek(sb_source_t *s, uint64_t abs_pos, sb_track_err_t *err) {
    return s->seek_fn(s, (int64_t)abs_pos, SB_SEEK_SET, NULL, err);
}

bool sb_source_seek_end(sb_source_t *s, int64_t rel, uint64_t *out_pos, sb_track_err_t *err) {
    return s->seek_fn(s, rel, SB_SEEK_END, out_pos, err);
}

uint64_t sb_source_pos(sb_source_t *s) {
    return s->pos_fn(s);
}
