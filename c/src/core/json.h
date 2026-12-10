#ifndef SB_CORE_JSON_H
#define SB_CORE_JSON_H

#include "core/buf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_JSON_MAX_DEPTH 64

typedef enum {
    SB_JSON_NULL = 0,
    SB_JSON_BOOL,
    SB_JSON_INT,
    SB_JSON_NUM,
    SB_JSON_STR,
    SB_JSON_ARR,
    SB_JSON_OBJ
} sb_json_type_t;

typedef struct sb_json sb_json_t;

typedef struct {
    const char *key;
    size_t key_len;
    sb_json_t *val;
} sb_json_kv_t;

struct sb_json {
    sb_json_type_t type;
    union {
        bool b;
        int64_t i;
        double d;
        struct {
            const char *ptr;
            size_t len;
        } s;
        struct {
            sb_json_t **items;
            size_t len;
        } arr;
        struct {
            sb_json_kv_t *entries;
            size_t len;
        } obj;
    } u;
};

/* Parse JSON text into arena. Returns root node on success, NULL on syntax/depth/OOM error. */
sb_json_t *sb_json_parse(sb_arena_t *arena, const char *input, size_t len,
                         char *err_buf, size_t err_cap);

/* Safe accessors (all accept NULL safely). */
const sb_json_t *sb_json_obj_get(const sb_json_t *obj, const char *key);
const sb_json_t *sb_json_arr_get(const sb_json_t *arr, size_t idx);
const sb_json_t *sb_json_ptr(const sb_json_t *root, const char *pointer);

const char *sb_json_str(const sb_json_t *v, const char *fallback);
bool sb_json_as_str(const sb_json_t *v, const char **out_ptr, size_t *out_len);
bool sb_json_as_bool(const sb_json_t *v, bool *out);
bool sb_json_as_i64(const sb_json_t *v, int64_t *out);
bool sb_json_as_u64(const sb_json_t *v, uint64_t *out);
bool sb_json_as_f64(const sb_json_t *v, double *out);

/* Zero-DOM streaming JSON writer backed by sb_buf_t. */
typedef struct {
    sb_buf_t *buf;
    bool pretty;
    bool failed;
    uint32_t depth;
    bool need_comma[SB_JSON_MAX_DEPTH + 1];
    bool expecting_val;
} sb_jw_t;

void sb_jw_init(sb_jw_t *jw, sb_buf_t *buf, bool pretty);
bool sb_jw_obj_begin(sb_jw_t *jw);
bool sb_jw_obj_end(sb_jw_t *jw);
bool sb_jw_arr_begin(sb_jw_t *jw);
bool sb_jw_arr_end(sb_jw_t *jw);
bool sb_jw_key(sb_jw_t *jw, const char *key);
bool sb_jw_keyn(sb_jw_t *jw, const char *key, size_t len);
bool sb_jw_str(sb_jw_t *jw, const char *s);
bool sb_jw_strn(sb_jw_t *jw, const char *s, size_t len);
bool sb_jw_bool(sb_jw_t *jw, bool v);
bool sb_jw_null(sb_jw_t *jw);
bool sb_jw_i64(sb_jw_t *jw, int64_t v);
bool sb_jw_u64(sb_jw_t *jw, uint64_t v);
bool sb_jw_f64(sb_jw_t *jw, double v);
bool sb_jw_raw(sb_jw_t *jw, const char *raw_json, size_t len);

bool sb_jw_kv_str(sb_jw_t *jw, const char *key, const char *s);
bool sb_jw_kv_bool(sb_jw_t *jw, const char *key, bool v);
bool sb_jw_kv_i64(sb_jw_t *jw, const char *key, int64_t v);
bool sb_jw_kv_u64(sb_jw_t *jw, const char *key, uint64_t v);
bool sb_jw_kv_f64(sb_jw_t *jw, const char *key, double v);
bool sb_jw_kv_null(sb_jw_t *jw, const char *key);

/* Serialize a parsed DOM node into jw. */
bool sb_jw_value(sb_jw_t *jw, const sb_json_t *v);

#endif /* SB_CORE_JSON_H */
