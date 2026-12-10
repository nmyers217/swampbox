#include "desktop/mpris.h"
#include "core/log.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DBUS_TYPE_METHOD_CALL   1U
#define DBUS_TYPE_METHOD_RETURN 2U
#define DBUS_TYPE_ERROR         3U
#define DBUS_TYPE_SIGNAL        4U

#define DBUS_FLAG_NO_REPLY_EXPECTED 0x01U

#define DBUS_HDR_PATH         1U
#define DBUS_HDR_INTERFACE    2U
#define DBUS_HDR_MEMBER       3U
#define DBUS_HDR_ERROR_NAME   4U
#define DBUS_HDR_REPLY_SERIAL 5U
#define DBUS_HDR_DESTINATION  6U
#define DBUS_HDR_SENDER       7U
#define DBUS_HDR_SIGNATURE    8U

#define MPRIS_BUS_NAME   "org.mpris.MediaPlayer2.swampbox"
#define MPRIS_OBJ_PATH   "/org/mpris/MediaPlayer2"
#define MPRIS_IFACE_ROOT "org.mpris.MediaPlayer2"
#define MPRIS_IFACE_PLY  "org.mpris.MediaPlayer2.Player"
#define DBUS_IFACE_PROPS "org.freedesktop.DBus.Properties"
#define DBUS_IFACE_INTRO "org.freedesktop.DBus.Introspectable"
#define DBUS_IFACE_PEER  "org.freedesktop.DBus.Peer"

#define MPRIS_MAX_MSG_BYTES (256U * 1024U)
#define MPRIS_MAX_TX_BYTES  (256U * 1024U)

typedef struct {
    bool playing;
    bool has_track;
    char *track_id_path;
    char *title;
    char **artists;
    size_t artist_count;
    char *album;
    char *art_url;
    int64_t position_us;
    uint64_t position_updated_ms;
    int64_t duration_us;
    double volume;
    bool can_next;
    bool can_prev;
    char *loop_status;
    bool shuffle;
} mpris_owned_state_t;

struct sb_mpris {
    sb_loop_t *loop;
    int fd;
    bool registered_on_loop;
    uint32_t next_serial;
    sb_mpris_cmd_fn on_cmd;
    void *ud;

    sb_buf_t rx;
    sb_buf_t tx;
    size_t tx_off;

    mpris_owned_state_t st;
};

static char *xstrdup(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static bool streq(const char *a, const char *b) {
    if (!a) a = "";
    if (!b) b = "";
    return strcmp(a, b) == 0;
}

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void owned_state_free(mpris_owned_state_t *s) {
    free(s->track_id_path);
    free(s->title);
    for (size_t i = 0; i < s->artist_count; i++) free(s->artists[i]);
    free(s->artists);
    free(s->album);
    free(s->art_url);
    free(s->loop_status);
    memset(s, 0, sizeof(*s));
}

static int64_t live_position_us(const mpris_owned_state_t *s) {
    if (!s->has_track) return 0;
    int64_t pos = s->position_us;
    if (s->playing && s->position_updated_ms > 0) {
        uint64_t now = mono_ms();
        if (now > s->position_updated_ms) {
            pos += (int64_t)(now - s->position_updated_ms) * 1000;
        }
    }
    if (pos < 0) pos = 0;
    if (s->duration_us > 0 && pos > s->duration_us) pos = s->duration_us;
    return pos;
}

static const char *playback_status_str(const mpris_owned_state_t *s) {
    if (!s->has_track) return "Stopped";
    return s->playing ? "Playing" : "Paused";
}

/* ---------- Little-endian D-Bus wire encoder ---------- */

static void dw_pad(sb_buf_t *b, size_t align) {
    static const uint8_t zeros[8] = {0};
    size_t rem = b->len & (align - 1U);
    if (rem != 0) {
        (void)sb_buf_append(b, zeros, align - rem);
    }
}

static void dw_u8(sb_buf_t *b, uint8_t v) {
    (void)sb_buf_append(b, &v, 1);
}

static void dw_u32(sb_buf_t *b, uint32_t v) {
    dw_pad(b, 4);
    uint8_t le[4] = {
        (uint8_t)(v & 0xFFU),
        (uint8_t)((v >> 8) & 0xFFU),
        (uint8_t)((v >> 16) & 0xFFU),
        (uint8_t)((v >> 24) & 0xFFU)
    };
    (void)sb_buf_append(b, le, 4);
}

static void dw_i64(sb_buf_t *b, int64_t sv) {
    uint64_t v = (uint64_t)sv;
    dw_pad(b, 8);
    uint8_t le[8];
    for (int i = 0; i < 8; i++) le[i] = (uint8_t)((v >> (i * 8)) & 0xFFU);
    (void)sb_buf_append(b, le, 8);
}

static void dw_f64(sb_buf_t *b, double dv) {
    uint64_t v = 0;
    memcpy(&v, &dv, sizeof(v));
    dw_i64(b, (int64_t)v);
}

static void dw_bool(sb_buf_t *b, bool v) {
    dw_u32(b, v ? 1U : 0U);
}

static void dw_str(sb_buf_t *b, const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    dw_u32(b, (uint32_t)n);
    if (n > 0) (void)sb_buf_append(b, s, n);
    dw_u8(b, 0);
}

static void dw_sig(sb_buf_t *b, const char *sig) {
    if (!sig) sig = "";
    size_t n = strlen(sig);
    if (n > 255) n = 255;
    dw_u8(b, (uint8_t)n);
    if (n > 0) (void)sb_buf_append(b, sig, n);
    dw_u8(b, 0);
}

static size_t dw_arr_begin(sb_buf_t *b, size_t elem_align) {
    dw_pad(b, 4);
    size_t len_pos = b->len;
    dw_u32(b, 0);
    if (elem_align > 4) dw_pad(b, elem_align);
    return len_pos;
}

static void dw_arr_end(sb_buf_t *b, size_t len_pos, size_t elem_align) {
    size_t data_start = len_pos + 4;
    if (elem_align > 4) {
        size_t rem = data_start & (elem_align - 1U);
        if (rem != 0) data_start += (elem_align - rem);
    }
    uint32_t byte_len = (uint32_t)(b->len - data_start);
    uint8_t le[4] = {
        (uint8_t)(byte_len & 0xFFU),
        (uint8_t)((byte_len >> 8) & 0xFFU),
        (uint8_t)((byte_len >> 16) & 0xFFU),
        (uint8_t)((byte_len >> 24) & 0xFFU)
    };
    memcpy(b->data + len_pos, le, 4);
}

static void dw_var_bool(sb_buf_t *b, bool v) {
    dw_sig(b, "b");
    dw_bool(b, v);
}

static void dw_var_str(sb_buf_t *b, const char *s) {
    dw_sig(b, "s");
    dw_str(b, s);
}

static void dw_var_objpath(sb_buf_t *b, const char *p) {
    dw_sig(b, "o");
    dw_str(b, p);
}

static void dw_var_i64(sb_buf_t *b, int64_t v) {
    dw_sig(b, "x");
    dw_i64(b, v);
}

static void dw_var_f64(sb_buf_t *b, double v) {
    dw_sig(b, "d");
    dw_f64(b, v);
}

static void dw_var_str_arr(sb_buf_t *b, const char *const *items, size_t count) {
    dw_sig(b, "as");
    size_t lp = dw_arr_begin(b, 4);
    for (size_t i = 0; i < count; i++) {
        dw_str(b, items[i]);
    }
    dw_arr_end(b, lp, 4);
}

static void dw_metadata_dict(sb_buf_t *b, const mpris_owned_state_t *s) {
    size_t lp = dw_arr_begin(b, 8);
    if (s->has_track && s->track_id_path && s->track_id_path[0]) {
        dw_pad(b, 8);
        dw_str(b, "mpris:trackid");
        dw_var_objpath(b, s->track_id_path);

        if (s->duration_us > 0) {
            dw_pad(b, 8);
            dw_str(b, "mpris:length");
            dw_var_i64(b, s->duration_us);
        }
        if (s->title && s->title[0]) {
            dw_pad(b, 8);
            dw_str(b, "xesam:title");
            dw_var_str(b, s->title);
        }
        if (s->artist_count > 0 && s->artists) {
            dw_pad(b, 8);
            dw_str(b, "xesam:artist");
            dw_var_str_arr(b, (const char *const *)s->artists, s->artist_count);
        }
        if (s->album && s->album[0]) {
            dw_pad(b, 8);
            dw_str(b, "xesam:album");
            dw_var_str(b, s->album);
        }
        if (s->art_url && s->art_url[0]) {
            dw_pad(b, 8);
            dw_str(b, "mpris:artUrl");
            dw_var_str(b, s->art_url);
        }
    }
    dw_arr_end(b, lp, 8);
}

static void dw_var_metadata(sb_buf_t *b, const mpris_owned_state_t *s) {
    dw_sig(b, "a{sv}");
    dw_metadata_dict(b, s);
}

static void dw_hdr_str(sb_buf_t *b, uint8_t code, const char *sig, const char *val) {
    dw_pad(b, 8);
    dw_u8(b, code);
    dw_sig(b, sig);
    if (strcmp(sig, "g") == 0) dw_sig(b, val);
    else dw_str(b, val);
}

static void dw_hdr_u32(sb_buf_t *b, uint8_t code, uint32_t val) {
    dw_pad(b, 8);
    dw_u8(b, code);
    dw_sig(b, "u");
    dw_u32(b, val);
}

typedef struct {
    uint8_t type;
    uint8_t flags;
    uint32_t serial;
    const char *path;
    const char *iface;
    const char *member;
    const char *error_name;
    uint32_t reply_serial;
    const char *dest;
    const char *sig;
} dbus_msg_hdr_t;

static void dbus_build_message(sb_buf_t *out, const dbus_msg_hdr_t *h,
                               const void *body, size_t body_len) {
    sb_buf_clear(out);
    dw_u8(out, 'l');
    dw_u8(out, h->type);
    dw_u8(out, h->flags);
    dw_u8(out, 1);
    dw_u32(out, (uint32_t)body_len);
    dw_u32(out, h->serial);

    size_t lp = dw_arr_begin(out, 8);
    if (h->path) dw_hdr_str(out, DBUS_HDR_PATH, "o", h->path);
    if (h->iface) dw_hdr_str(out, DBUS_HDR_INTERFACE, "s", h->iface);
    if (h->member) dw_hdr_str(out, DBUS_HDR_MEMBER, "s", h->member);
    if (h->error_name) dw_hdr_str(out, DBUS_HDR_ERROR_NAME, "s", h->error_name);
    if (h->reply_serial) dw_hdr_u32(out, DBUS_HDR_REPLY_SERIAL, h->reply_serial);
    if (h->dest) dw_hdr_str(out, DBUS_HDR_DESTINATION, "s", h->dest);
    if (h->sig && h->sig[0]) dw_hdr_str(out, DBUS_HDR_SIGNATURE, "g", h->sig);
    dw_arr_end(out, lp, 8);

    dw_pad(out, 8);
    if (body && body_len > 0) {
        (void)sb_buf_append(out, body, body_len);
    }
}

/* ---------- D-Bus wire decoder (supports 'l' and 'B') ---------- */

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    bool big_endian;
} dr_t;

static bool dr_pad(dr_t *r, size_t align) {
    size_t rem = r->pos & (align - 1U);
    if (rem != 0) {
        size_t skip = align - rem;
        if (r->pos + skip > r->len) return false;
        r->pos += skip;
    }
    return true;
}

static bool dr_u8(dr_t *r, uint8_t *out) {
    if (r->pos + 1 > r->len) return false;
    *out = r->buf[r->pos++];
    return true;
}

static bool dr_u32(dr_t *r, uint32_t *out) {
    if (!dr_pad(r, 4) || r->pos + 4 > r->len) return false;
    const uint8_t *p = r->buf + r->pos;
    r->pos += 4;
    if (r->big_endian) {
        *out = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    } else {
        *out = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    return true;
}

static bool dr_i64(dr_t *r, int64_t *out) {
    if (!dr_pad(r, 8) || r->pos + 8 > r->len) return false;
    const uint8_t *p = r->buf + r->pos;
    r->pos += 8;
    uint64_t v = 0;
    if (r->big_endian) {
        for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    } else {
        for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    }
    *out = (int64_t)v;
    return true;
}

static bool dr_f64(dr_t *r, double *out) {
    int64_t raw = 0;
    if (!dr_i64(r, &raw)) return false;
    uint64_t u = (uint64_t)raw;
    memcpy(out, &u, sizeof(*out));
    return true;
}

static bool dr_str(dr_t *r, const char **out, size_t *out_len) {
    uint32_t slen = 0;
    if (!dr_u32(r, &slen)) return false;
    if (r->pos + (size_t)slen + 1 > r->len) return false;
    if (r->buf[r->pos + slen] != '\0') return false;
    *out = (const char *)(r->buf + r->pos);
    if (out_len) *out_len = slen;
    r->pos += (size_t)slen + 1;
    return true;
}

static bool dr_sig(dr_t *r, const char **out) {
    uint8_t slen = 0;
    if (!dr_u8(r, &slen)) return false;
    if (r->pos + (size_t)slen + 1 > r->len) return false;
    if (r->buf[r->pos + slen] != '\0') return false;
    *out = (const char *)(r->buf + r->pos);
    r->pos += (size_t)slen + 1;
    return true;
}

static bool dr_skip_value(dr_t *r, const char *sig) {
    if (!sig || !sig[0]) return true;
    switch (sig[0]) {
        case 'y': { uint8_t v; return dr_u8(r, &v); }
        case 'b':
        case 'u':
        case 'i':
        case 'h': { uint32_t v; return dr_u32(r, &v); }
        case 'n':
        case 'q': {
            if (!dr_pad(r, 2) || r->pos + 2 > r->len) return false;
            r->pos += 2;
            return true;
        }
        case 'x':
        case 't':
        case 'd': { int64_t v; return dr_i64(r, &v); }
        case 's':
        case 'o': { const char *s; return dr_str(r, &s, NULL); }
        case 'g': { const char *s; return dr_sig(r, &s); }
        case 'v': {
            const char *vs = NULL;
            return dr_sig(r, &vs) && dr_skip_value(r, vs);
        }
        case 'a': {
            uint32_t blen = 0;
            if (!dr_u32(r, &blen)) return false;
            char next = sig[1];
            if (next == '(' || next == '{' || next == 'x' || next == 't' || next == 'd') {
                if (!dr_pad(r, 8)) return false;
            }
            if (r->pos + blen > r->len) return false;
            r->pos += blen;
            return true;
        }
        default:
            return false;
    }
}

/* ---------- Address parsing & SASL handshake ---------- */

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void unescape_dbus_val(const char *src, size_t len, char *dst, size_t cap) {
    size_t w = 0;
    for (size_t i = 0; i < len && w + 1 < cap; i++) {
        if (src[i] == '%' && i + 2 < len) {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[w++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        dst[w++] = src[i];
    }
    dst[w] = '\0';
}

bool sb_mpris_parse_bus_addr(const char *addr, char *path_out, size_t path_cap, bool *is_abstract) {
    if (!addr || !path_out || path_cap == 0 || !is_abstract) return false;
    *is_abstract = false;
    path_out[0] = '\0';

    const char *p = addr;
    while (*p) {
        const char *semi = strchr(p, ';');
        size_t entry_len = semi ? (size_t)(semi - p) : strlen(p);
        if (entry_len > 5 && strncmp(p, "unix:", 5) == 0) {
            const char *kv = p + 5;
            const char *end = p + entry_len;
            while (kv < end) {
                const char *comma = memchr(kv, ',', (size_t)(end - kv));
                const char *kv_end = comma ? comma : end;
                size_t kv_len = (size_t)(kv_end - kv);
                if (kv_len > 5 && strncmp(kv, "path=", 5) == 0) {
                    *is_abstract = false;
                    unescape_dbus_val(kv + 5, kv_len - 5, path_out, path_cap);
                    return path_out[0] != '\0';
                }
                if (kv_len > 9 && strncmp(kv, "abstract=", 9) == 0) {
                    *is_abstract = true;
                    unescape_dbus_val(kv + 9, kv_len - 9, path_out, path_cap);
                    return path_out[0] != '\0';
                }
                kv = comma ? (comma + 1) : end;
            }
        }
        if (!semi) break;
        p = semi + 1;
    }
    return false;
}

static bool write_all_timeout(int fd, const void *buf, size_t len, int timeout_ms) {
    const uint8_t *p = buf;
    size_t off = 0;
    while (off < len) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) return false;
        ssize_t w = send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (w > 0) off += (size_t)w;
        else if (w < 0 && errno == EINTR) continue;
        else return false;
    }
    return true;
}

static bool read_crlf_line(int fd, char *out, size_t cap, int timeout_ms) {
    size_t n = 0;
    while (n + 1 < cap) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) return false;
        char ch = 0;
        ssize_t r = read(fd, &ch, 1);
        if (r == 1) {
            out[n++] = ch;
            if (n >= 2 && out[n - 2] == '\r' && out[n - 1] == '\n') {
                out[n - 2] = '\0';
                return true;
            }
        } else if (r < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return false;
}

static bool sasl_auth_external(int fd) {
    char uid_dec[32];
    snprintf(uid_dec, sizeof(uid_dec), "%u", (unsigned)getuid());
    char uid_hex[65];
    static const char hex[] = "0123456789abcdef";
    size_t ulen = strlen(uid_dec);
    for (size_t i = 0; i < ulen; i++) {
        uint8_t c = (uint8_t)uid_dec[i];
        uid_hex[i * 2] = hex[c >> 4];
        uid_hex[i * 2 + 1] = hex[c & 0x0F];
    }
    uid_hex[ulen * 2] = '\0';

    char auth[128];
    auth[0] = '\0'; /* mandatory NUL credentials byte */
    int n = snprintf(auth + 1, sizeof(auth) - 1, "AUTH EXTERNAL %s\r\n", uid_hex);
    if (n <= 0 || (size_t)n + 1 >= sizeof(auth)) return false;

    if (!write_all_timeout(fd, auth, (size_t)n + 1, 2000)) return false;
    char line[256];
    if (!read_crlf_line(fd, line, sizeof(line), 2000)) return false;
    if (strncmp(line, "OK ", 3) != 0) return false;

    static const char begin[] = "BEGIN\r\n";
    return write_all_timeout(fd, begin, sizeof(begin) - 1, 2000);
}

/* ---------- TX queue & framing ---------- */

static bool mpris_flush_tx(sb_mpris_t *m) {
    while (m->tx_off < m->tx.len) {
        ssize_t w = send(m->fd, m->tx.data + m->tx_off, m->tx.len - m->tx_off, MSG_NOSIGNAL);
        if (w > 0) {
            m->tx_off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (m->registered_on_loop) {
                (void)sb_loop_mod_fd(m->loop, m->fd, SB_EV_READ | SB_EV_WRITE);
            }
            return true;
        } else {
            return false;
        }
    }
    m->tx.len = 0;
    m->tx_off = 0;
    if (m->registered_on_loop) {
        (void)sb_loop_mod_fd(m->loop, m->fd, SB_EV_READ);
    }
    return true;
}

static bool mpris_queue_msg(sb_mpris_t *m, const void *data, size_t len) {
    if (!m || m->fd < 0) return false;
    size_t pending = m->tx.len - m->tx_off;
    if (pending + len > MPRIS_MAX_TX_BYTES) return false;
    if (m->tx_off > 0 && m->tx_off == m->tx.len) {
        m->tx.len = 0;
        m->tx_off = 0;
    } else if (m->tx_off > 4096) {
        size_t rem = m->tx.len - m->tx_off;
        memmove(m->tx.data, m->tx.data + m->tx_off, rem);
        m->tx.len = rem;
        m->tx_off = 0;
    }
    if (!sb_buf_append(&m->tx, data, len)) return false;
    return mpris_flush_tx(m);
}

static uint32_t next_serial(sb_mpris_t *m) {
    m->next_serial++;
    if (m->next_serial == 0) m->next_serial = 1;
    return m->next_serial;
}

static void mpris_send_reply(sb_mpris_t *m, const char *dest, uint32_t reply_serial,
                             const char *sig, const void *body, size_t body_len) {
    dbus_msg_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.type = DBUS_TYPE_METHOD_RETURN;
    h.serial = next_serial(m);
    h.reply_serial = reply_serial;
    h.dest = dest;
    h.sig = sig;

    sb_buf_t msg;
    sb_buf_init(&msg);
    dbus_build_message(&msg, &h, body, body_len);
    (void)mpris_queue_msg(m, msg.data, msg.len);
    sb_buf_free(&msg);
}

static void mpris_send_error(sb_mpris_t *m, const char *dest, uint32_t reply_serial,
                             const char *err_name, const char *err_msg) {
    sb_buf_t body;
    sb_buf_init(&body);
    dw_str(&body, err_msg ? err_msg : "");

    dbus_msg_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.type = DBUS_TYPE_ERROR;
    h.serial = next_serial(m);
    h.reply_serial = reply_serial;
    h.dest = dest;
    h.error_name = err_name;
    h.sig = "s";

    sb_buf_t msg;
    sb_buf_init(&msg);
    dbus_build_message(&msg, &h, body.data, body.len);
    (void)mpris_queue_msg(m, msg.data, msg.len);
    sb_buf_free(&msg);
    sb_buf_free(&body);
}

/* ---------- Introspection & Property encoding ---------- */

static const char MPRIS_INTROSPECT_XML[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node>\n"
    "  <interface name=\"org.freedesktop.DBus.Introspectable\">\n"
    "    <method name=\"Introspect\"><arg name=\"xml_data\" type=\"s\" direction=\"out\"/></method>\n"
    "  </interface>\n"
    "  <interface name=\"org.freedesktop.DBus.Peer\">\n"
    "    <method name=\"Ping\"/>\n"
    "  </interface>\n"
    "  <interface name=\"org.freedesktop.DBus.Properties\">\n"
    "    <method name=\"Get\">\n"
    "      <arg name=\"interface_name\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"property_name\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"value\" type=\"v\" direction=\"out\"/>\n"
    "    </method>\n"
    "    <method name=\"GetAll\">\n"
    "      <arg name=\"interface_name\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"properties\" type=\"a{sv}\" direction=\"out\"/>\n"
    "    </method>\n"
    "    <method name=\"Set\">\n"
    "      <arg name=\"interface_name\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"property_name\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"value\" type=\"v\" direction=\"in\"/>\n"
    "    </method>\n"
    "    <signal name=\"PropertiesChanged\">\n"
    "      <arg name=\"interface_name\" type=\"s\"/>\n"
    "      <arg name=\"changed_properties\" type=\"a{sv}\"/>\n"
    "      <arg name=\"invalidated_properties\" type=\"as\"/>\n"
    "    </signal>\n"
    "  </interface>\n"
    "  <interface name=\"org.mpris.MediaPlayer2\">\n"
    "    <method name=\"Raise\"/>\n"
    "    <method name=\"Quit\"/>\n"
    "    <property name=\"CanQuit\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"CanRaise\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"HasTrackList\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"Identity\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"DesktopEntry\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"SupportedUriSchemes\" type=\"as\" access=\"read\"/>\n"
    "    <property name=\"SupportedMimeTypes\" type=\"as\" access=\"read\"/>\n"
    "  </interface>\n"
    "  <interface name=\"org.mpris.MediaPlayer2.Player\">\n"
    "    <method name=\"Next\"/>\n"
    "    <method name=\"Previous\"/>\n"
    "    <method name=\"Pause\"/>\n"
    "    <method name=\"PlayPause\"/>\n"
    "    <method name=\"Stop\"/>\n"
    "    <method name=\"Play\"/>\n"
    "    <method name=\"Seek\"><arg name=\"Offset\" type=\"x\" direction=\"in\"/></method>\n"
    "    <method name=\"SetPosition\">\n"
    "      <arg name=\"TrackId\" type=\"o\" direction=\"in\"/>\n"
    "      <arg name=\"Position\" type=\"x\" direction=\"in\"/>\n"
    "    </method>\n"
    "    <method name=\"OpenUri\"><arg name=\"Uri\" type=\"s\" direction=\"in\"/></method>\n"
    "    <property name=\"PlaybackStatus\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"LoopStatus\" type=\"s\" access=\"read\"/>\n"
    "    <property name=\"Rate\" type=\"d\" access=\"read\"/>\n"
    "    <property name=\"Shuffle\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"Metadata\" type=\"a{sv}\" access=\"read\"/>\n"
    "    <property name=\"Volume\" type=\"d\" access=\"readwrite\"/>\n"
    "    <property name=\"Position\" type=\"x\" access=\"read\"/>\n"
    "    <property name=\"MinimumRate\" type=\"d\" access=\"read\"/>\n"
    "    <property name=\"MaximumRate\" type=\"d\" access=\"read\"/>\n"
    "    <property name=\"CanGoNext\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"CanGoPrevious\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"CanPlay\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"CanPause\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"CanSeek\" type=\"b\" access=\"read\"/>\n"
    "    <property name=\"CanControl\" type=\"b\" access=\"read\"/>\n"
    "  </interface>\n"
    "</node>\n";

static bool encode_property_variant(const mpris_owned_state_t *s, const char *iface,
                                    const char *prop, sb_buf_t *out) {
    if (strcmp(iface, MPRIS_IFACE_ROOT) == 0) {
        if (strcmp(prop, "CanQuit") == 0) { dw_var_bool(out, false); return true; }
        if (strcmp(prop, "CanRaise") == 0) { dw_var_bool(out, false); return true; }
        if (strcmp(prop, "HasTrackList") == 0) { dw_var_bool(out, false); return true; }
        if (strcmp(prop, "Identity") == 0) { dw_var_str(out, "Swampbox"); return true; }
        if (strcmp(prop, "DesktopEntry") == 0) { dw_var_str(out, "swampbox"); return true; }
        if (strcmp(prop, "SupportedUriSchemes") == 0) { dw_var_str_arr(out, NULL, 0); return true; }
        if (strcmp(prop, "SupportedMimeTypes") == 0) { dw_var_str_arr(out, NULL, 0); return true; }
        return false;
    }
    if (strcmp(iface, MPRIS_IFACE_PLY) == 0) {
        if (strcmp(prop, "PlaybackStatus") == 0) { dw_var_str(out, playback_status_str(s)); return true; }
        if (strcmp(prop, "LoopStatus") == 0) { dw_var_str(out, (s->loop_status && s->loop_status[0]) ? s->loop_status : "None"); return true; }
        if (strcmp(prop, "Rate") == 0 || strcmp(prop, "MinimumRate") == 0 || strcmp(prop, "MaximumRate") == 0) {
            dw_var_f64(out, 1.0);
            return true;
        }
        if (strcmp(prop, "Shuffle") == 0) { dw_var_bool(out, s->shuffle); return true; }
        if (strcmp(prop, "Metadata") == 0) { dw_var_metadata(out, s); return true; }
        if (strcmp(prop, "Volume") == 0) { dw_var_f64(out, s->volume); return true; }
        if (strcmp(prop, "Position") == 0) { dw_var_i64(out, live_position_us(s)); return true; }
        if (strcmp(prop, "CanGoNext") == 0) { dw_var_bool(out, s->can_next); return true; }
        if (strcmp(prop, "CanGoPrevious") == 0) { dw_var_bool(out, s->can_prev); return true; }
        if (strcmp(prop, "CanPlay") == 0) { dw_var_bool(out, true); return true; }
        if (strcmp(prop, "CanPause") == 0) { dw_var_bool(out, true); return true; }
        if (strcmp(prop, "CanSeek") == 0) { dw_var_bool(out, s->has_track); return true; }
        if (strcmp(prop, "CanControl") == 0) { dw_var_bool(out, true); return true; }
        return false;
    }
    return false;
}

static void encode_all_props(const mpris_owned_state_t *s, const char *iface, sb_buf_t *out) {
    static const char *const root_props[] = {
        "CanQuit", "CanRaise", "HasTrackList", "Identity", "DesktopEntry",
        "SupportedUriSchemes", "SupportedMimeTypes"
    };
    static const char *const ply_props[] = {
        "PlaybackStatus", "LoopStatus", "Rate", "Shuffle", "Metadata",
        "Volume", "Position", "MinimumRate", "MaximumRate",
        "CanGoNext", "CanGoPrevious", "CanPlay", "CanPause", "CanSeek", "CanControl"
    };

    const char *const *list = NULL;
    size_t count = 0;
    if (strcmp(iface, MPRIS_IFACE_ROOT) == 0) {
        list = root_props;
        count = sizeof(root_props) / sizeof(root_props[0]);
    } else if (strcmp(iface, MPRIS_IFACE_PLY) == 0) {
        list = ply_props;
        count = sizeof(ply_props) / sizeof(ply_props[0]);
    }

    size_t lp = dw_arr_begin(out, 8);
    for (size_t i = 0; i < count; i++) {
        dw_pad(out, 8);
        dw_str(out, list[i]);
        (void)encode_property_variant(s, iface, list[i], out);
    }
    dw_arr_end(out, lp, 8);
}

/* ---------- Incoming message handler ---------- */

static void handle_method_call(sb_mpris_t *m, uint32_t serial, uint8_t flags,
                               const char *sender, const char *path,
                               const char *iface, const char *member,
                               dr_t *body) {
    bool no_reply = (flags & DBUS_FLAG_NO_REPLY_EXPECTED) != 0;
    if (!path) path = "";
    if (!iface) iface = "";
    if (!member) member = "";

    if (strcmp(iface, DBUS_IFACE_PEER) == 0 && strcmp(member, "Ping") == 0) {
        if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
        return;
    }

    if (strcmp(iface, DBUS_IFACE_INTRO) == 0 && strcmp(member, "Introspect") == 0) {
        const char *xml = MPRIS_INTROSPECT_XML;
        if (strcmp(path, "/") == 0) xml = "<node><node name=\"org\"/></node>";
        else if (strcmp(path, "/org") == 0) xml = "<node><node name=\"mpris\"/></node>";
        else if (strcmp(path, "/org/mpris") == 0) xml = "<node><node name=\"MediaPlayer2\"/></node>";
        if (!no_reply) {
            sb_buf_t rep;
            sb_buf_init(&rep);
            dw_str(&rep, xml);
            mpris_send_reply(m, sender, serial, "s", rep.data, rep.len);
            sb_buf_free(&rep);
        }
        return;
    }

    if (strcmp(path, MPRIS_OBJ_PATH) != 0) {
        if (!no_reply) {
            mpris_send_error(m, sender, serial, "org.freedesktop.DBus.Error.UnknownObject",
                             "unknown object path");
        }
        return;
    }

    if (strcmp(iface, DBUS_IFACE_PROPS) == 0) {
        if (strcmp(member, "Get") == 0) {
            const char *pi = NULL;
            const char *pn = NULL;
            if (!dr_str(body, &pi, NULL) || !dr_str(body, &pn, NULL)) {
                if (!no_reply) mpris_send_error(m, sender, serial, "org.freedesktop.DBus.Error.InvalidArgs", "bad args");
                return;
            }
            sb_buf_t rep;
            sb_buf_init(&rep);
            if (encode_property_variant(&m->st, pi, pn, &rep)) {
                if (!no_reply) mpris_send_reply(m, sender, serial, "v", rep.data, rep.len);
            } else {
                if (!no_reply) mpris_send_error(m, sender, serial, "org.freedesktop.DBus.Error.UnknownProperty", "unknown property");
            }
            sb_buf_free(&rep);
            return;
        }
        if (strcmp(member, "GetAll") == 0) {
            const char *pi = NULL;
            if (!dr_str(body, &pi, NULL)) {
                if (!no_reply) mpris_send_error(m, sender, serial, "org.freedesktop.DBus.Error.InvalidArgs", "bad args");
                return;
            }
            sb_buf_t rep;
            sb_buf_init(&rep);
            encode_all_props(&m->st, pi, &rep);
            if (!no_reply) mpris_send_reply(m, sender, serial, "a{sv}", rep.data, rep.len);
            sb_buf_free(&rep);
            return;
        }
        if (strcmp(member, "Set") == 0) {
            const char *pi = NULL;
            const char *pn = NULL;
            const char *vs = NULL;
            if (!dr_str(body, &pi, NULL) || !dr_str(body, &pn, NULL) || !dr_sig(body, &vs)) {
                if (!no_reply) mpris_send_error(m, sender, serial, "org.freedesktop.DBus.Error.InvalidArgs", "bad args");
                return;
            }
            if (strcmp(pi, MPRIS_IFACE_PLY) == 0 && strcmp(pn, "Volume") == 0 && strcmp(vs, "d") == 0) {
                double v = 0.0;
                if (dr_f64(body, &v)) {
                    if (v < 0.0) v = 0.0;
                    if (v > 1.0) v = 1.0;
                    if (m->on_cmd) m->on_cmd(SB_MPRIS_SET_VOL, v, m->ud);
                    if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
                    return;
                }
            }
            if (!no_reply) {
                mpris_send_error(m, sender, serial, "org.freedesktop.DBus.Error.PropertyReadOnly",
                                 "property is read-only");
            }
            return;
        }
    }

    if (strcmp(iface, MPRIS_IFACE_ROOT) == 0) {
        if (strcmp(member, "Raise") == 0 || strcmp(member, "Quit") == 0) {
            if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
            return;
        }
    }

    if (strcmp(iface, MPRIS_IFACE_PLY) == 0) {
        if (strcmp(member, "Play") == 0) {
            if (m->on_cmd) m->on_cmd(SB_MPRIS_PLAY, 0.0, m->ud);
            if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
            return;
        }
        if (strcmp(member, "Pause") == 0) {
            if (m->on_cmd) m->on_cmd(SB_MPRIS_PAUSE, 0.0, m->ud);
            if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
            return;
        }
        if (strcmp(member, "PlayPause") == 0) {
            if (m->on_cmd) m->on_cmd(SB_MPRIS_PLAY_PAUSE, 0.0, m->ud);
            if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
            return;
        }
        if (strcmp(member, "Stop") == 0) {
            if (m->on_cmd) m->on_cmd(SB_MPRIS_STOP, 0.0, m->ud);
            if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
            return;
        }
        if (strcmp(member, "Next") == 0) {
            if (m->on_cmd) m->on_cmd(SB_MPRIS_NEXT, 0.0, m->ud);
            if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
            return;
        }
        if (strcmp(member, "Previous") == 0) {
            if (m->on_cmd) m->on_cmd(SB_MPRIS_PREVIOUS, 0.0, m->ud);
            if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
            return;
        }
        if (strcmp(member, "Seek") == 0) {
            int64_t offset_us = 0;
            if (dr_i64(body, &offset_us)) {
                if (m->on_cmd) m->on_cmd(SB_MPRIS_SEEK_REL, (double)offset_us / 1000000.0, m->ud);
                if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
                return;
            }
        }
        if (strcmp(member, "SetPosition") == 0) {
            const char *tid = NULL;
            int64_t pos_us = 0;
            if (dr_str(body, &tid, NULL) && dr_i64(body, &pos_us)) {
                if (pos_us < 0) pos_us = 0;
                if (m->on_cmd) m->on_cmd(SB_MPRIS_SET_POS, (double)pos_us / 1000000.0, m->ud);
                if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
                return;
            }
        }
        if (strcmp(member, "OpenUri") == 0) {
            if (!no_reply) mpris_send_reply(m, sender, serial, NULL, NULL, 0);
            return;
        }
    }

    if (!no_reply) {
        mpris_send_error(m, sender, serial, "org.freedesktop.DBus.Error.UnknownMethod",
                         "unknown method");
    }
}

static bool process_rx_messages(sb_mpris_t *m) {
    size_t consumed = 0;
    while (m->rx.len - consumed >= 16) {
        const uint8_t *base = (const uint8_t *)m->rx.data + consumed;
        size_t avail = m->rx.len - consumed;
        if (base[0] != 'l' && base[0] != 'B') return false;
        bool be = (base[0] == 'B');

        dr_t hr = { .buf = base, .len = avail, .pos = 4, .big_endian = be };
        uint32_t body_len = 0, serial = 0, fields_len = 0;
        if (!dr_u32(&hr, &body_len) || !dr_u32(&hr, &serial) || !dr_u32(&hr, &fields_len)) {
            return false;
        }
        size_t hdr_end = 16U + (size_t)fields_len;
        size_t body_off = (hdr_end + 7U) & ~7U;
        size_t total_len = body_off + (size_t)body_len;
        if (total_len > MPRIS_MAX_MSG_BYTES) return false;
        if (avail < total_len) break;

        uint8_t msg_type = base[1];
        uint8_t flags = base[2];

        if (msg_type == DBUS_TYPE_METHOD_CALL) {
            const char *path = NULL;
            const char *iface = NULL;
            const char *member = NULL;
            const char *sender = NULL;

            dr_t fr = { .buf = base, .len = hdr_end, .pos = 16, .big_endian = be };
            while (fr.pos < hdr_end) {
                if (!dr_pad(&fr, 8)) break;
                if (fr.pos >= hdr_end) break;
                uint8_t code = 0;
                const char *vsig = NULL;
                if (!dr_u8(&fr, &code) || !dr_sig(&fr, &vsig)) break;
                if (code == DBUS_HDR_PATH && strcmp(vsig, "o") == 0) {
                    (void)dr_str(&fr, &path, NULL);
                } else if (code == DBUS_HDR_INTERFACE && strcmp(vsig, "s") == 0) {
                    (void)dr_str(&fr, &iface, NULL);
                } else if (code == DBUS_HDR_MEMBER && strcmp(vsig, "s") == 0) {
                    (void)dr_str(&fr, &member, NULL);
                } else if (code == DBUS_HDR_SENDER && strcmp(vsig, "s") == 0) {
                    (void)dr_str(&fr, &sender, NULL);
                } else {
                    if (!dr_skip_value(&fr, vsig)) break;
                }
            }

            dr_t br = { .buf = base + body_off, .len = body_len, .pos = 0, .big_endian = be };
            handle_method_call(m, serial, flags, sender, path, iface, member, &br);
        }

        consumed += total_len;
    }

    if (consumed > 0) {
        size_t rem = m->rx.len - consumed;
        if (rem > 0) memmove(m->rx.data, m->rx.data + consumed, rem);
        m->rx.len = rem;
    }
    return true;
}

static void on_dbus_event(sb_loop_t *loop, int fd, uint32_t events, void *ud) {
    (void)loop;
    sb_mpris_t *m = ud;

    if (events & SB_EV_WRITE) {
        if (!mpris_flush_tx(m)) goto disconnect;
    }

    if (events & (SB_EV_READ | SB_EV_HUP | SB_EV_ERR)) {
        char tmp[4096];
        for (;;) {
            ssize_t n = read(fd, tmp, sizeof(tmp));
            if (n > 0) {
                if (m->rx.len + (size_t)n > MPRIS_MAX_MSG_BYTES) goto disconnect;
                if (!sb_buf_append(&m->rx, tmp, (size_t)n)) goto disconnect;
                if (!process_rx_messages(m)) goto disconnect;
            } else if (n == 0) {
                goto disconnect;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                goto disconnect;
            }
        }
    }
    return;

disconnect:
    SB_WARN("mpris", "D-Bus session bus disconnected");
    if (m->registered_on_loop && m->fd >= 0) {
        sb_loop_del_fd(m->loop, m->fd);
        m->registered_on_loop = false;
    }
    if (m->fd >= 0) {
        close(m->fd);
        m->fd = -1;
    }
}

sb_mpris_t *sb_mpris_start(sb_loop_t *loop, sb_mpris_cmd_fn on_cmd, void *ud) {
    if (!loop) return NULL;

    char fallback_addr[256];
    const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
    if (!addr || !addr[0]) {
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        if (!xdg || !xdg[0]) return NULL;
        snprintf(fallback_addr, sizeof(fallback_addr), "unix:path=%.220s/bus", xdg);
        addr = fallback_addr;
    }

    char sock_path[256];
    bool is_abstract = false;
    if (!sb_mpris_parse_bus_addr(addr, sock_path, sizeof(sock_path), &is_abstract)) {
        SB_WARN("mpris", "unsupported DBUS_SESSION_BUS_ADDRESS: %s", addr);
        return NULL;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    socklen_t sa_len = 0;
    size_t plen = strlen(sock_path);
    if (is_abstract) {
        if (plen + 1 >= sizeof(sa.sun_path)) { close(fd); return NULL; }
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, sock_path, plen);
        sa_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + plen);
    } else {
        if (plen >= sizeof(sa.sun_path)) { close(fd); return NULL; }
        memcpy(sa.sun_path, sock_path, plen + 1);
        sa_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + plen + 1);
    }

    if (connect(fd, (struct sockaddr *)&sa, sa_len) != 0) {
        SB_DEBUG("mpris", "cannot connect session bus (%s): %s", sock_path, strerror(errno));
        close(fd);
        return NULL;
    }

    if (!sasl_auth_external(fd)) {
        SB_WARN("mpris", "D-Bus EXTERNAL auth failed");
        close(fd);
        return NULL;
    }

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    sb_mpris_t *m = calloc(1, sizeof(*m));
    if (!m) {
        close(fd);
        return NULL;
    }
    m->loop = loop;
    m->fd = fd;
    m->on_cmd = on_cmd;
    m->ud = ud;
    m->st.volume = 1.0;
    m->st.loop_status = xstrdup("None");
    sb_buf_init(&m->rx);
    sb_buf_init(&m->tx);

    /* Send Hello() */
    dbus_msg_hdr_t hello_h;
    memset(&hello_h, 0, sizeof(hello_h));
    hello_h.type = DBUS_TYPE_METHOD_CALL;
    hello_h.serial = next_serial(m);
    hello_h.path = "/org/freedesktop/DBus";
    hello_h.iface = "org.freedesktop.DBus";
    hello_h.member = "Hello";
    hello_h.dest = "org.freedesktop.DBus";

    sb_buf_t msg;
    sb_buf_init(&msg);
    dbus_build_message(&msg, &hello_h, NULL, 0);
    (void)mpris_queue_msg(m, msg.data, msg.len);

    /* Send RequestName("org.mpris.MediaPlayer2.swampbox", DBUS_NAME_FLAG_DO_NOT_QUEUE = 4) */
    sb_buf_t req_body;
    sb_buf_init(&req_body);
    dw_str(&req_body, MPRIS_BUS_NAME);
    dw_u32(&req_body, 4U);

    dbus_msg_hdr_t req_h;
    memset(&req_h, 0, sizeof(req_h));
    req_h.type = DBUS_TYPE_METHOD_CALL;
    req_h.serial = next_serial(m);
    req_h.path = "/org/freedesktop/DBus";
    req_h.iface = "org.freedesktop.DBus";
    req_h.member = "RequestName";
    req_h.dest = "org.freedesktop.DBus";
    req_h.sig = "su";

    dbus_build_message(&msg, &req_h, req_body.data, req_body.len);
    (void)mpris_queue_msg(m, msg.data, msg.len);
    sb_buf_free(&req_body);
    sb_buf_free(&msg);

    uint32_t evs = SB_EV_READ | (m->tx_off < m->tx.len ? SB_EV_WRITE : 0U);
    if (!sb_loop_add_fd(loop, fd, evs, on_dbus_event, m)) {
        sb_mpris_free(m);
        return NULL;
    }
    m->registered_on_loop = true;
    SB_INFO("mpris", "registered native MPRIS2 service at %s (raw D-Bus socket)", MPRIS_BUS_NAME);
    return m;
}

void sb_mpris_free(sb_mpris_t *m) {
    if (!m) return;
    if (m->registered_on_loop && m->fd >= 0) {
        sb_loop_del_fd(m->loop, m->fd);
        m->registered_on_loop = false;
    }
    if (m->fd >= 0) {
        close(m->fd);
        m->fd = -1;
    }
    owned_state_free(&m->st);
    sb_buf_free(&m->rx);
    sb_buf_free(&m->tx);
    free(m);
}

static void build_track_id_path(const char *video_id, char *out, size_t cap) {
    if (!video_id || !video_id[0]) {
        out[0] = '\0';
        return;
    }
    char clean[128];
    size_t i = 0;
    for (; video_id[i] && i + 1 < sizeof(clean); i++) {
        unsigned char c = (unsigned char)video_id[i];
        clean[i] = isalnum(c) ? (char)c : '_';
    }
    clean[i] = '\0';
    snprintf(out, cap, "/org/mpris/MediaPlayer2/Swampbox/Track/%s", clean);
}

static bool artists_equal(const mpris_owned_state_t *s, const char *const *artists, size_t count) {
    if (s->artist_count != count) return false;
    for (size_t i = 0; i < count; i++) {
        if (!streq(s->artists[i], artists ? artists[i] : "")) return false;
    }
    return true;
}

void sb_mpris_update(sb_mpris_t *m, const sb_mpris_state_t *next) {
    if (!m || !next) return;

    char track_path[256];
    if (next->has_track && next->video_id && next->video_id[0]) {
        build_track_id_path(next->video_id, track_path, sizeof(track_path));
    } else {
        track_path[0] = '\0';
    }

    const char *next_loop = (next->loop_status && next->loop_status[0]) ? next->loop_status : "None";
    int64_t next_dur_us = (isfinite(next->duration_secs) && next->duration_secs > 0.0)
                              ? (int64_t)(next->duration_secs * 1000000.0)
                              : 0;
    int64_t next_pos_us = (isfinite(next->position_secs) && next->position_secs > 0.0)
                              ? (int64_t)(next->position_secs * 1000000.0)
                              : 0;
    double next_vol = (double)(next->volume > 100 ? 100 : next->volume) / 100.0;

    bool status_chg = (m->st.playing != next->playing) || (m->st.has_track != next->has_track);
    bool meta_chg = (m->st.has_track != next->has_track) ||
                    !streq(m->st.track_id_path, track_path) ||
                    !streq(m->st.title, next->title) ||
                    !streq(m->st.album, next->album) ||
                    !streq(m->st.art_url, next->art_url) ||
                    (m->st.duration_us != next_dur_us) ||
                    !artists_equal(&m->st, next->artists, next->artist_count);
    bool vol_chg = fabs(m->st.volume - next_vol) > 0.005;
    bool next_chg = (m->st.can_next != next->can_next);
    bool prev_chg = (m->st.can_prev != next->can_prev);
    bool loop_chg = !streq(m->st.loop_status, next_loop);
    bool shuf_chg = (m->st.shuffle != next->shuffle);
    bool seek_chg = (m->st.has_track != next->has_track);

    m->st.playing = next->playing;
    m->st.has_track = next->has_track;
    free(m->st.track_id_path);
    m->st.track_id_path = xstrdup(track_path);
    free(m->st.title);
    m->st.title = xstrdup(next->title);
    for (size_t i = 0; i < m->st.artist_count; i++) free(m->st.artists[i]);
    free(m->st.artists);
    m->st.artists = NULL;
    m->st.artist_count = 0;
    if (next->artist_count > 0 && next->artists) {
        m->st.artists = calloc(next->artist_count, sizeof(char *));
        if (m->st.artists) {
            for (size_t i = 0; i < next->artist_count; i++) {
                m->st.artists[i] = xstrdup(next->artists[i]);
            }
            m->st.artist_count = next->artist_count;
        }
    }
    free(m->st.album);
    m->st.album = xstrdup(next->album);
    free(m->st.art_url);
    m->st.art_url = xstrdup(next->art_url);
    m->st.position_us = next_pos_us;
    m->st.position_updated_ms = mono_ms();
    m->st.duration_us = next_dur_us;
    m->st.volume = next_vol;
    m->st.can_next = next->can_next;
    m->st.can_prev = next->can_prev;
    free(m->st.loop_status);
    m->st.loop_status = xstrdup(next_loop);
    m->st.shuffle = next->shuffle;

    if (m->fd < 0) return;
    if (!status_chg && !meta_chg && !vol_chg && !next_chg && !prev_chg && !loop_chg && !shuf_chg && !seek_chg) {
        return;
    }

    sb_buf_t body;
    sb_buf_init(&body);
    dw_str(&body, MPRIS_IFACE_PLY);
    size_t lp = dw_arr_begin(&body, 8);
    if (status_chg) {
        dw_pad(&body, 8);
        dw_str(&body, "PlaybackStatus");
        dw_var_str(&body, playback_status_str(&m->st));
    }
    if (meta_chg) {
        dw_pad(&body, 8);
        dw_str(&body, "Metadata");
        dw_var_metadata(&body, &m->st);
    }
    if (vol_chg) {
        dw_pad(&body, 8);
        dw_str(&body, "Volume");
        dw_var_f64(&body, m->st.volume);
    }
    if (next_chg) {
        dw_pad(&body, 8);
        dw_str(&body, "CanGoNext");
        dw_var_bool(&body, m->st.can_next);
    }
    if (prev_chg) {
        dw_pad(&body, 8);
        dw_str(&body, "CanGoPrevious");
        dw_var_bool(&body, m->st.can_prev);
    }
    if (loop_chg) {
        dw_pad(&body, 8);
        dw_str(&body, "LoopStatus");
        dw_var_str(&body, m->st.loop_status);
    }
    if (shuf_chg) {
        dw_pad(&body, 8);
        dw_str(&body, "Shuffle");
        dw_var_bool(&body, m->st.shuffle);
    }
    if (seek_chg) {
        dw_pad(&body, 8);
        dw_str(&body, "CanSeek");
        dw_var_bool(&body, m->st.has_track);
    }
    dw_arr_end(&body, lp, 8);

    /* invalidated_properties: empty as */
    size_t inv_lp = dw_arr_begin(&body, 4);
    dw_arr_end(&body, inv_lp, 4);

    dbus_msg_hdr_t sig_h;
    memset(&sig_h, 0, sizeof(sig_h));
    sig_h.type = DBUS_TYPE_SIGNAL;
    sig_h.serial = next_serial(m);
    sig_h.path = MPRIS_OBJ_PATH;
    sig_h.iface = DBUS_IFACE_PROPS;
    sig_h.member = "PropertiesChanged";
    sig_h.sig = "sa{sv}as";

    sb_buf_t msg;
    sb_buf_init(&msg);
    dbus_build_message(&msg, &sig_h, body.data, body.len);
    (void)mpris_queue_msg(m, msg.data, msg.len);
    sb_buf_free(&msg);
    sb_buf_free(&body);
}

bool sb_mpris_build_test_properties_changed(const sb_mpris_state_t *st, sb_buf_t *out) {
    if (!st || !out) return false;
    mpris_owned_state_t owned;
    memset(&owned, 0, sizeof(owned));
    char path[256] = {0};
    if (st->has_track && st->video_id) build_track_id_path(st->video_id, path, sizeof(path));
    owned.playing = st->playing;
    owned.has_track = st->has_track;
    owned.track_id_path = xstrdup(path);
    owned.title = xstrdup(st->title);
    owned.album = xstrdup(st->album);
    owned.art_url = xstrdup(st->art_url);
    owned.duration_us = (int64_t)(st->duration_secs * 1000000.0);
    owned.volume = (double)st->volume / 100.0;
    owned.loop_status = xstrdup(st->loop_status ? st->loop_status : "None");
    owned.shuffle = st->shuffle;

    sb_buf_t body;
    sb_buf_init(&body);
    dw_str(&body, MPRIS_IFACE_PLY);
    size_t lp = dw_arr_begin(&body, 8);
    dw_pad(&body, 8);
    dw_str(&body, "PlaybackStatus");
    dw_var_str(&body, playback_status_str(&owned));
    dw_pad(&body, 8);
    dw_str(&body, "Metadata");
    dw_var_metadata(&body, &owned);
    dw_arr_end(&body, lp, 8);
    size_t inv = dw_arr_begin(&body, 4);
    dw_arr_end(&body, inv, 4);

    dbus_msg_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.type = DBUS_TYPE_SIGNAL;
    h.serial = 1;
    h.path = MPRIS_OBJ_PATH;
    h.iface = DBUS_IFACE_PROPS;
    h.member = "PropertiesChanged";
    h.sig = "sa{sv}as";

    dbus_build_message(out, &h, body.data, body.len);
    sb_buf_free(&body);
    owned_state_free(&owned);
    return out->len >= 16;
}
