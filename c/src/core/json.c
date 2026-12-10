#include "core/json.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    sb_slice_t s;
    sb_arena_t *arena;
    char *err_buf;
    size_t err_cap;
    unsigned depth;
} json_parser_t;

static void set_err(json_parser_t *p, const char *msg) {
    if (p->err_buf && p->err_cap > 0 && p->err_buf[0] == '\0') {
        snprintf(p->err_buf, p->err_cap, "%s at byte %zu", msg, p->s.pos);
    }
}

static void skip_ws(json_parser_t *p) {
    uint8_t c;
    while (sb_slice_peek(&p->s, &c)) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            p->s.pos++;
        } else {
            break;
        }
    }
}

static int hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static bool parse_hex4(json_parser_t *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t c;
        if (!sb_slice_get_u8(&p->s, &c)) return false;
        int h = hex_val(c);
        if (h < 0) return false;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return true;
}

static bool append_utf8(sb_buf_t *b, uint32_t cp) {
    if (cp <= 0x7FU) {
        return sb_buf_append_ch(b, (char)cp);
    }
    if (cp <= 0x7FFU) {
        char u[2] = {
            (char)(0xC0U | (cp >> 6)),
            (char)(0x80U | (cp & 0x3FU))
        };
        return sb_buf_append(b, u, 2);
    }
    if (cp <= 0xFFFFU) {
        char u[3] = {
            (char)(0xE0U | (cp >> 12)),
            (char)(0x80U | ((cp >> 6) & 0x3FU)),
            (char)(0x80U | (cp & 0x3FU))
        };
        return sb_buf_append(b, u, 3);
    }
    if (cp <= 0x10FFFFU) {
        char u[4] = {
            (char)(0xF0U | (cp >> 18)),
            (char)(0x80U | ((cp >> 12) & 0x3FU)),
            (char)(0x80U | ((cp >> 6) & 0x3FU)),
            (char)(0x80U | (cp & 0x3FU))
        };
        return sb_buf_append(b, u, 4);
    }
    return false;
}

static bool parse_string_raw(json_parser_t *p, const char **out_ptr, size_t *out_len) {
    uint8_t c;
    if (!sb_slice_get_u8(&p->s, &c) || c != '"') {
        set_err(p, "expected '\"'");
        return false;
    }

    /* Fast path: scan for closing quote without escapes. */
    size_t start = p->s.pos;
    bool has_escape = false;
    while (p->s.pos < p->s.len) {
        uint8_t ch = p->s.ptr[p->s.pos];
        if (ch == '"') {
            if (!has_escape) {
                size_t len = p->s.pos - start;
                p->s.pos++;
                char *dup = sb_arena_strndup(p->arena, (const char *)(p->s.ptr + start), len);
                if (!dup) {
                    set_err(p, "out of memory");
                    return false;
                }
                *out_ptr = dup;
                *out_len = len;
                return true;
            }
            break;
        }
        if (ch == '\\') {
            has_escape = true;
            break;
        }
        if (ch < 0x20) {
            set_err(p, "unescaped control character in string");
            return false;
        }
        p->s.pos++;
    }

    if (!has_escape) {
        set_err(p, "unterminated string");
        return false;
    }

    /* Slow path: decode escape sequences. */
    sb_buf_t tmp;
    sb_buf_init(&tmp);
    if (!sb_buf_append(&tmp, p->s.ptr + start, p->s.pos - start)) {
        sb_buf_free(&tmp);
        set_err(p, "out of memory");
        return false;
    }

    while (sb_slice_get_u8(&p->s, &c)) {
        if (c == '"') {
            char *dup = sb_arena_strndup(p->arena, tmp.data ? tmp.data : "", tmp.len);
            size_t len = tmp.len;
            sb_buf_free(&tmp);
            if (!dup) {
                set_err(p, "out of memory");
                return false;
            }
            *out_ptr = dup;
            *out_len = len;
            return true;
        }
        if (c < 0x20) {
            sb_buf_free(&tmp);
            set_err(p, "unescaped control character in string");
            return false;
        }
        if (c != '\\') {
            if (!sb_buf_append_ch(&tmp, (char)c)) {
                sb_buf_free(&tmp);
                set_err(p, "out of memory");
                return false;
            }
            continue;
        }
        uint8_t esc;
        if (!sb_slice_get_u8(&p->s, &esc)) {
            sb_buf_free(&tmp);
            set_err(p, "unterminated escape");
            return false;
        }
        switch (esc) {
            case '"':  if (!sb_buf_append_ch(&tmp, '"'))  goto oom; break;
            case '\\': if (!sb_buf_append_ch(&tmp, '\\')) goto oom; break;
            case '/':  if (!sb_buf_append_ch(&tmp, '/'))  goto oom; break;
            case 'b':  if (!sb_buf_append_ch(&tmp, '\b')) goto oom; break;
            case 'f':  if (!sb_buf_append_ch(&tmp, '\f')) goto oom; break;
            case 'n':  if (!sb_buf_append_ch(&tmp, '\n')) goto oom; break;
            case 'r':  if (!sb_buf_append_ch(&tmp, '\r')) goto oom; break;
            case 't':  if (!sb_buf_append_ch(&tmp, '\t')) goto oom; break;
            case 'u': {
                uint32_t cp = 0;
                if (!parse_hex4(p, &cp)) {
                    sb_buf_free(&tmp);
                    set_err(p, "invalid unicode escape");
                    return false;
                }
                if (cp >= 0xD800U && cp <= 0xDBFFU) {
                    /* High surrogate: require low surrogate pair. */
                    uint8_t b1, b2;
                    uint32_t low = 0;
                    if (!sb_slice_get_u8(&p->s, &b1) || b1 != '\\' ||
                        !sb_slice_get_u8(&p->s, &b2) || b2 != 'u' ||
                        !parse_hex4(p, &low) || low < 0xDC00U || low > 0xDFFFU) {
                        sb_buf_free(&tmp);
                        set_err(p, "invalid UTF-16 surrogate pair");
                        return false;
                    }
                    cp = 0x10000U + (((cp - 0xD800U) << 10) | (low - 0xDC00U));
                } else if (cp >= 0xDC00U && cp <= 0xDFFFU) {
                    sb_buf_free(&tmp);
                    set_err(p, "unpaired low surrogate");
                    return false;
                }
                if (!append_utf8(&tmp, cp)) goto oom;
                break;
            }
            default:
                sb_buf_free(&tmp);
                set_err(p, "invalid escape sequence");
                return false;
        }
    }

    sb_buf_free(&tmp);
    set_err(p, "unterminated string");
    return false;
oom:
    sb_buf_free(&tmp);
    set_err(p, "out of memory");
    return false;
}

static sb_json_t *alloc_node(json_parser_t *p, sb_json_type_t type) {
    sb_json_t *node = sb_arena_alloc(p->arena, sizeof(sb_json_t), _Alignof(sb_json_t));
    if (!node) {
        set_err(p, "out of memory");
        return NULL;
    }
    memset(node, 0, sizeof(*node));
    node->type = type;
    return node;
}

static sb_json_t *parse_value(json_parser_t *p);

static sb_json_t *parse_number(json_parser_t *p) {
    size_t start = p->s.pos;
    bool is_float = false;
    uint8_t c;

    if (sb_slice_peek(&p->s, &c) && c == '-') {
        p->s.pos++;
    }
    if (!sb_slice_peek(&p->s, &c)) {
        set_err(p, "invalid number");
        return NULL;
    }
    if (c == '0') {
        p->s.pos++;
    } else if (c >= '1' && c <= '9') {
        p->s.pos++;
        while (sb_slice_peek(&p->s, &c) && c >= '0' && c <= '9') {
            p->s.pos++;
        }
    } else {
        set_err(p, "invalid number");
        return NULL;
    }

    if (sb_slice_peek(&p->s, &c) && c == '.') {
        is_float = true;
        p->s.pos++;
        if (!sb_slice_peek(&p->s, &c) || c < '0' || c > '9') {
            set_err(p, "invalid fraction");
            return NULL;
        }
        while (sb_slice_peek(&p->s, &c) && c >= '0' && c <= '9') {
            p->s.pos++;
        }
    }

    if (sb_slice_peek(&p->s, &c) && (c == 'e' || c == 'E')) {
        is_float = true;
        p->s.pos++;
        if (sb_slice_peek(&p->s, &c) && (c == '+' || c == '-')) {
            p->s.pos++;
        }
        if (!sb_slice_peek(&p->s, &c) || c < '0' || c > '9') {
            set_err(p, "invalid exponent");
            return NULL;
        }
        while (sb_slice_peek(&p->s, &c) && c >= '0' && c <= '9') {
            p->s.pos++;
        }
    }

    size_t nlen = p->s.pos - start;
    char stack_buf[64];
    char *num_str = stack_buf;
    if (nlen >= sizeof(stack_buf)) {
        num_str = malloc(nlen + 1);
        if (!num_str) {
            set_err(p, "out of memory");
            return NULL;
        }
    }
    memcpy(num_str, p->s.ptr + start, nlen);
    num_str[nlen] = '\0';

    sb_json_t *node = NULL;
    if (!is_float) {
        errno = 0;
        char *end = NULL;
        long long iv = strtoll(num_str, &end, 10);
        if (errno == 0 && end == num_str + nlen) {
            node = alloc_node(p, SB_JSON_INT);
            if (node) node->u.i = (int64_t)iv;
        }
    }
    if (!node) {
        errno = 0;
        char *end = NULL;
        double dv = strtod(num_str, &end);
        if (errno == ERANGE || end != num_str + nlen || !isfinite(dv)) {
            if (num_str != stack_buf) free(num_str);
            set_err(p, "number out of range");
            return NULL;
        }
        node = alloc_node(p, SB_JSON_NUM);
        if (node) node->u.d = dv;
    }

    if (num_str != stack_buf) free(num_str);
    return node;
}

static sb_json_t *parse_array(json_parser_t *p) {
    if (p->depth >= SB_JSON_MAX_DEPTH) {
        set_err(p, "maximum nesting depth exceeded");
        return NULL;
    }
    p->depth++;
    p->s.pos++; /* '[' */
    skip_ws(p);

    sb_json_t *node = alloc_node(p, SB_JSON_ARR);
    if (!node) {
        p->depth--;
        return NULL;
    }

    uint8_t c;
    if (sb_slice_peek(&p->s, &c) && c == ']') {
        p->s.pos++;
        p->depth--;
        return node;
    }

    sb_json_t **items = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        skip_ws(p);
        sb_json_t *elem = parse_value(p);
        if (!elem) goto fail;

        if (len == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            sb_json_t **ni = realloc(items, ncap * sizeof(*ni));
            if (!ni) {
                set_err(p, "out of memory");
                goto fail;
            }
            items = ni;
            cap = ncap;
        }
        items[len++] = elem;

        skip_ws(p);
        if (!sb_slice_get_u8(&p->s, &c)) {
            set_err(p, "unterminated array");
            goto fail;
        }
        if (c == ']') break;
        if (c != ',') {
            set_err(p, "expected ',' or ']'");
            goto fail;
        }
    }

    sb_json_t **stored = sb_arena_alloc(p->arena, len * sizeof(*stored), _Alignof(sb_json_t *));
    if (!stored) {
        set_err(p, "out of memory");
        goto fail;
    }
    memcpy(stored, items, len * sizeof(*stored));
    free(items);
    node->u.arr.items = stored;
    node->u.arr.len = len;
    p->depth--;
    return node;

fail:
    free(items);
    p->depth--;
    return NULL;
}

static sb_json_t *parse_object(json_parser_t *p) {
    if (p->depth >= SB_JSON_MAX_DEPTH) {
        set_err(p, "maximum nesting depth exceeded");
        return NULL;
    }
    p->depth++;
    p->s.pos++; /* '{' */
    skip_ws(p);

    sb_json_t *node = alloc_node(p, SB_JSON_OBJ);
    if (!node) {
        p->depth--;
        return NULL;
    }

    uint8_t c;
    if (sb_slice_peek(&p->s, &c) && c == '}') {
        p->s.pos++;
        p->depth--;
        return node;
    }

    sb_json_kv_t *entries = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        skip_ws(p);
        const char *kptr = NULL;
        size_t klen = 0;
        if (!parse_string_raw(p, &kptr, &klen)) goto fail;

        skip_ws(p);
        if (!sb_slice_get_u8(&p->s, &c) || c != ':') {
            set_err(p, "expected ':'");
            goto fail;
        }
        skip_ws(p);
        sb_json_t *val = parse_value(p);
        if (!val) goto fail;

        if (len == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            sb_json_kv_t *ne = realloc(entries, ncap * sizeof(*ne));
            if (!ne) {
                set_err(p, "out of memory");
                goto fail;
            }
            entries = ne;
            cap = ncap;
        }
        entries[len].key = kptr;
        entries[len].key_len = klen;
        entries[len].val = val;
        len++;

        skip_ws(p);
        if (!sb_slice_get_u8(&p->s, &c)) {
            set_err(p, "unterminated object");
            goto fail;
        }
        if (c == '}') break;
        if (c != ',') {
            set_err(p, "expected ',' or '}'");
            goto fail;
        }
    }

    sb_json_kv_t *stored = sb_arena_alloc(p->arena, len * sizeof(*stored), _Alignof(sb_json_kv_t));
    if (!stored) {
        set_err(p, "out of memory");
        goto fail;
    }
    memcpy(stored, entries, len * sizeof(*stored));
    free(entries);
    node->u.obj.entries = stored;
    node->u.obj.len = len;
    p->depth--;
    return node;

fail:
    free(entries);
    p->depth--;
    return NULL;
}

static bool match_lit(json_parser_t *p, const char *lit, size_t n) {
    const uint8_t *raw = NULL;
    if (!sb_slice_take(&p->s, n, &raw)) return false;
    return memcmp(raw, lit, n) == 0;
}

static sb_json_t *parse_value(json_parser_t *p) {
    skip_ws(p);
    uint8_t c;
    if (!sb_slice_peek(&p->s, &c)) {
        set_err(p, "unexpected end of JSON");
        return NULL;
    }
    switch (c) {
        case '{': return parse_object(p);
        case '[': return parse_array(p);
        case '"': {
            const char *sp = NULL;
            size_t sl = 0;
            if (!parse_string_raw(p, &sp, &sl)) return NULL;
            sb_json_t *node = alloc_node(p, SB_JSON_STR);
            if (!node) return NULL;
            node->u.s.ptr = sp;
            node->u.s.len = sl;
            return node;
        }
        case 't':
            if (!match_lit(p, "true", 4)) { set_err(p, "invalid literal"); return NULL; }
            {
                sb_json_t *node = alloc_node(p, SB_JSON_BOOL);
                if (node) node->u.b = true;
                return node;
            }
        case 'f':
            if (!match_lit(p, "false", 5)) { set_err(p, "invalid literal"); return NULL; }
            {
                sb_json_t *node = alloc_node(p, SB_JSON_BOOL);
                if (node) node->u.b = false;
                return node;
            }
        case 'n':
            if (!match_lit(p, "null", 4)) { set_err(p, "invalid literal"); return NULL; }
            return alloc_node(p, SB_JSON_NULL);
        default:
            if (c == '-' || (c >= '0' && c <= '9')) {
                return parse_number(p);
            }
            set_err(p, "unexpected character");
            return NULL;
    }
}

sb_json_t *sb_json_parse(sb_arena_t *arena, const char *input, size_t len,
                         char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!arena || !input) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "null input");
        return NULL;
    }
    json_parser_t p = {
        .s = sb_slice_from(input, len),
        .arena = arena,
        .err_buf = err_buf,
        .err_cap = err_cap,
        .depth = 0
    };
    sb_json_t *root = parse_value(&p);
    if (!root) return NULL;
    skip_ws(&p);
    if (!sb_slice_eof(&p.s)) {
        set_err(&p, "trailing characters");
        return NULL;
    }
    return root;
}

/* ---- Accessors ---- */

const sb_json_t *sb_json_obj_get(const sb_json_t *obj, const char *key) {
    if (!obj || obj->type != SB_JSON_OBJ || !key) return NULL;
    size_t klen = strlen(key);
    /* Reverse scan so duplicate keys match serde_json's last-wins behavior. */
    for (size_t i = obj->u.obj.len; i > 0; i--) {
        const sb_json_kv_t *e = &obj->u.obj.entries[i - 1];
        if (e->key_len == klen && memcmp(e->key, key, klen) == 0) {
            return e->val;
        }
    }
    return NULL;
}

const sb_json_t *sb_json_arr_get(const sb_json_t *arr, size_t idx) {
    if (!arr || arr->type != SB_JSON_ARR || idx >= arr->u.arr.len) return NULL;
    return arr->u.arr.items[idx];
}

const sb_json_t *sb_json_ptr(const sb_json_t *root, const char *pointer) {
    if (!root || !pointer) return NULL;
    if (*pointer == '\0') return root;
    if (*pointer != '/') return NULL;

    const sb_json_t *cur = root;
    const char *p = pointer;
    while (*p == '/') {
        p++;
        const char *slash = strchr(p, '/');
        size_t tlen = slash ? (size_t)(slash - p) : strlen(p);

        char seg[128];
        size_t slen = 0;
        for (size_t i = 0; i < tlen && slen + 1 < sizeof(seg); i++) {
            if (p[i] == '~' && i + 1 < tlen) {
                if (p[i + 1] == '0') { seg[slen++] = '~'; i++; continue; }
                if (p[i + 1] == '1') { seg[slen++] = '/'; i++; continue; }
            }
            seg[slen++] = p[i];
        }
        seg[slen] = '\0';

        if (cur->type == SB_JSON_OBJ) {
            cur = sb_json_obj_get(cur, seg);
        } else if (cur->type == SB_JSON_ARR) {
            char *end = NULL;
            unsigned long idx = strtoul(seg, &end, 10);
            if (!end || *end != '\0') return NULL;
            cur = sb_json_arr_get(cur, (size_t)idx);
        } else {
            return NULL;
        }
        if (!cur) return NULL;
        if (!slash) break;
        p = slash;
    }
    return cur;
}

const char *sb_json_str(const sb_json_t *v, const char *fallback) {
    if (v && v->type == SB_JSON_STR) return v->u.s.ptr;
    return fallback;
}

bool sb_json_as_str(const sb_json_t *v, const char **out_ptr, size_t *out_len) {
    if (!v || v->type != SB_JSON_STR) return false;
    if (out_ptr) *out_ptr = v->u.s.ptr;
    if (out_len) *out_len = v->u.s.len;
    return true;
}

bool sb_json_as_bool(const sb_json_t *v, bool *out) {
    if (!v || v->type != SB_JSON_BOOL) return false;
    if (out) *out = v->u.b;
    return true;
}

bool sb_json_as_i64(const sb_json_t *v, int64_t *out) {
    if (!v) return false;
    if (v->type == SB_JSON_INT) {
        if (out) *out = v->u.i;
        return true;
    }
    if (v->type == SB_JSON_NUM && floor(v->u.d) == v->u.d &&
        v->u.d >= -9223372036854775808.0 && v->u.d < 9223372036854775808.0) {
        if (out) *out = (int64_t)v->u.d;
        return true;
    }
    return false;
}

bool sb_json_as_u64(const sb_json_t *v, uint64_t *out) {
    int64_t iv = 0;
    if (!sb_json_as_i64(v, &iv) || iv < 0) return false;
    if (out) *out = (uint64_t)iv;
    return true;
}

bool sb_json_as_f64(const sb_json_t *v, double *out) {
    if (!v) return false;
    if (v->type == SB_JSON_INT) {
        if (out) *out = (double)v->u.i;
        return true;
    }
    if (v->type == SB_JSON_NUM) {
        if (out) *out = v->u.d;
        return true;
    }
    return false;
}

/* ---- Streaming Writer ---- */

void sb_jw_init(sb_jw_t *jw, sb_buf_t *buf, bool pretty) {
    memset(jw, 0, sizeof(*jw));
    jw->buf = buf;
    jw->pretty = pretty;
}

static bool jw_indent(sb_jw_t *jw) {
    if (!jw->pretty) return true;
    if (!sb_buf_append_ch(jw->buf, '\n')) return false;
    for (uint32_t i = 0; i < jw->depth; i++) {
        if (!sb_buf_append(jw->buf, "  ", 2)) return false;
    }
    return true;
}

static bool jw_before_elem(sb_jw_t *jw) {
    if (jw->failed) return false;
    if (jw->expecting_val) {
        jw->expecting_val = false;
        return true;
    }
    if (jw->depth > 0) {
        if (jw->need_comma[jw->depth]) {
            if (!sb_buf_append_ch(jw->buf, ',')) { jw->failed = true; return false; }
        }
        if (!jw_indent(jw)) { jw->failed = true; return false; }
        jw->need_comma[jw->depth] = true;
    }
    return true;
}

static bool jw_write_escaped(sb_jw_t *jw, const char *s, size_t len) {
    if (!sb_buf_append_ch(jw->buf, '"')) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  if (!sb_buf_append(jw->buf, "\\\"", 2)) return false; break;
            case '\\': if (!sb_buf_append(jw->buf, "\\\\", 2)) return false; break;
            case '\b': if (!sb_buf_append(jw->buf, "\\b", 2))  return false; break;
            case '\f': if (!sb_buf_append(jw->buf, "\\f", 2))  return false; break;
            case '\n': if (!sb_buf_append(jw->buf, "\\n", 2))  return false; break;
            case '\r': if (!sb_buf_append(jw->buf, "\\r", 2))  return false; break;
            case '\t': if (!sb_buf_append(jw->buf, "\\t", 2))  return false; break;
            default:
                if (c < 0x20) {
                    char esc[7];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
                    if (!sb_buf_append(jw->buf, esc, 6)) return false;
                } else {
                    if (!sb_buf_append_ch(jw->buf, (char)c)) return false;
                }
                break;
        }
    }
    return sb_buf_append_ch(jw->buf, '"');
}

bool sb_jw_obj_begin(sb_jw_t *jw) {
    if (jw->depth >= SB_JSON_MAX_DEPTH) { jw->failed = true; return false; }
    if (!jw_before_elem(jw)) return false;
    if (!sb_buf_append_ch(jw->buf, '{')) { jw->failed = true; return false; }
    jw->depth++;
    jw->need_comma[jw->depth] = false;
    return true;
}

bool sb_jw_obj_end(sb_jw_t *jw) {
    if (jw->failed || jw->depth == 0) { jw->failed = true; return false; }
    bool non_empty = jw->need_comma[jw->depth];
    jw->depth--;
    if (non_empty && !jw_indent(jw)) { jw->failed = true; return false; }
    if (!sb_buf_append_ch(jw->buf, '}')) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_arr_begin(sb_jw_t *jw) {
    if (jw->depth >= SB_JSON_MAX_DEPTH) { jw->failed = true; return false; }
    if (!jw_before_elem(jw)) return false;
    if (!sb_buf_append_ch(jw->buf, '[')) { jw->failed = true; return false; }
    jw->depth++;
    jw->need_comma[jw->depth] = false;
    return true;
}

bool sb_jw_arr_end(sb_jw_t *jw) {
    if (jw->failed || jw->depth == 0) { jw->failed = true; return false; }
    bool non_empty = jw->need_comma[jw->depth];
    jw->depth--;
    if (non_empty && !jw_indent(jw)) { jw->failed = true; return false; }
    if (!sb_buf_append_ch(jw->buf, ']')) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_keyn(sb_jw_t *jw, const char *key, size_t len) {
    if (!jw_before_elem(jw)) return false;
    if (!jw_write_escaped(jw, key ? key : "", len)) { jw->failed = true; return false; }
    const char *sep = jw->pretty ? ": " : ":";
    if (!sb_buf_append_str(jw->buf, sep)) { jw->failed = true; return false; }
    jw->expecting_val = true;
    return true;
}

bool sb_jw_key(sb_jw_t *jw, const char *key) {
    return sb_jw_keyn(jw, key, key ? strlen(key) : 0);
}

bool sb_jw_strn(sb_jw_t *jw, const char *s, size_t len) {
    if (!jw_before_elem(jw)) return false;
    if (!jw_write_escaped(jw, s ? s : "", len)) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_str(sb_jw_t *jw, const char *s) {
    return sb_jw_strn(jw, s, s ? strlen(s) : 0);
}

bool sb_jw_bool(sb_jw_t *jw, bool v) {
    if (!jw_before_elem(jw)) return false;
    if (!sb_buf_append_str(jw->buf, v ? "true" : "false")) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_null(sb_jw_t *jw) {
    if (!jw_before_elem(jw)) return false;
    if (!sb_buf_append_str(jw->buf, "null")) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_i64(sb_jw_t *jw, int64_t v) {
    if (!jw_before_elem(jw)) return false;
    if (!sb_buf_appendf(jw->buf, "%" PRId64, v)) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_u64(sb_jw_t *jw, uint64_t v) {
    if (!jw_before_elem(jw)) return false;
    if (!sb_buf_appendf(jw->buf, "%" PRIu64, v)) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_f64(sb_jw_t *jw, double v) {
    if (!jw_before_elem(jw)) return false;
    if (!isfinite(v)) {
        if (!sb_buf_append_str(jw->buf, "null")) { jw->failed = true; return false; }
        return true;
    }
    if (!sb_buf_appendf(jw->buf, "%.15g", v)) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_raw(sb_jw_t *jw, const char *raw_json, size_t len) {
    if (!jw_before_elem(jw)) return false;
    if (!sb_buf_append(jw->buf, raw_json, len)) { jw->failed = true; return false; }
    return true;
}

bool sb_jw_kv_str(sb_jw_t *jw, const char *key, const char *s) {
    return sb_jw_key(jw, key) && sb_jw_str(jw, s);
}

bool sb_jw_kv_bool(sb_jw_t *jw, const char *key, bool v) {
    return sb_jw_key(jw, key) && sb_jw_bool(jw, v);
}

bool sb_jw_kv_i64(sb_jw_t *jw, const char *key, int64_t v) {
    return sb_jw_key(jw, key) && sb_jw_i64(jw, v);
}

bool sb_jw_kv_u64(sb_jw_t *jw, const char *key, uint64_t v) {
    return sb_jw_key(jw, key) && sb_jw_u64(jw, v);
}

bool sb_jw_kv_f64(sb_jw_t *jw, const char *key, double v) {
    return sb_jw_key(jw, key) && sb_jw_f64(jw, v);
}

bool sb_jw_kv_null(sb_jw_t *jw, const char *key) {
    return sb_jw_key(jw, key) && sb_jw_null(jw);
}

bool sb_jw_value(sb_jw_t *jw, const sb_json_t *v) {
    if (!v) return sb_jw_null(jw);
    switch (v->type) {
        case SB_JSON_NULL: return sb_jw_null(jw);
        case SB_JSON_BOOL: return sb_jw_bool(jw, v->u.b);
        case SB_JSON_INT:  return sb_jw_i64(jw, v->u.i);
        case SB_JSON_NUM:  return sb_jw_f64(jw, v->u.d);
        case SB_JSON_STR:  return sb_jw_strn(jw, v->u.s.ptr, v->u.s.len);
        case SB_JSON_ARR:
            if (!sb_jw_arr_begin(jw)) return false;
            for (size_t i = 0; i < v->u.arr.len; i++) {
                if (!sb_jw_value(jw, v->u.arr.items[i])) return false;
            }
            return sb_jw_arr_end(jw);
        case SB_JSON_OBJ:
            if (!sb_jw_obj_begin(jw)) return false;
            for (size_t i = 0; i < v->u.obj.len; i++) {
                const sb_json_kv_t *e = &v->u.obj.entries[i];
                if (!sb_jw_keyn(jw, e->key, e->key_len)) return false;
                if (!sb_jw_value(jw, e->val)) return false;
            }
            return sb_jw_obj_end(jw);
    }
    return false;
}
