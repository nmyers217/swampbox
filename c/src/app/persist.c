#include "app/persist.h"
#include "core/buf.h"
#include "core/config.h"
#include "core/json.h"
#include "core/log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SB_PERSIST_VERSION 1U
#define SB_PERSIST_MAX_QUEUE 500U
#define SB_PERSIST_MAX_FILE_BYTES (4U * 1024U * 1024U)

void sb_persisted_state_init(sb_persisted_state_t *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    sb_track_list_init(&st->queue);
    sb_eq_config_init(&st->eq);
    st->volume = 100;
}

void sb_persisted_state_free(sb_persisted_state_t *st) {
    if (!st) return;
    sb_track_list_free(&st->queue);
    free(st->continuation);
    memset(st, 0, sizeof(*st));
}

static bool persist_path(const char *data_dir, char *out, size_t cap) {
    if (!data_dir || !data_dir[0]) return false;
    int n = snprintf(out, cap, "%s/playback_state.json", data_dir);
    return n > 0 && (size_t)n < cap;
}

bool sb_persist_save(const char *data_dir, const sb_persisted_state_t *st) {
    char path[SB_PATH_MAX];
    if (!st || !persist_path(data_dir, path, sizeof(path))) return false;

    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, false);

    sb_jw_obj_begin(&jw);
    sb_jw_kv_u64(&jw, "version", SB_PERSIST_VERSION);
    sb_jw_kv_str(&jw, "accountKey", st->account_key);

    sb_jw_key(&jw, "queue");
    sb_jw_arr_begin(&jw);
    size_t limit = st->queue.len < SB_PERSIST_MAX_QUEUE ? st->queue.len : SB_PERSIST_MAX_QUEUE;
    for (size_t i = 0; i < limit; i++) {
        sb_track_write_json(&jw, &st->queue.items[i]);
    }
    sb_jw_arr_end(&jw);

    sb_jw_key(&jw, "index");
    if (st->has_index && st->index < limit) {
        sb_jw_u64(&jw, (uint64_t)st->index);
    } else {
        sb_jw_null(&jw);
    }

    sb_jw_kv_str(&jw, "continuation", st->continuation ? st->continuation : "");
    sb_jw_kv_f64(&jw, "position", (isfinite(st->position) && st->position >= 0.0) ? st->position : 0.0);
    sb_jw_kv_f64(&jw, "duration", (isfinite(st->duration) && st->duration >= 0.0) ? st->duration : 0.0);
    sb_jw_kv_bool(&jw, "playing", st->playing);
    sb_jw_kv_u64(&jw, "volume", st->volume > 100 ? 100 : st->volume);
    sb_jw_kv_bool(&jw, "muted", st->muted);
    sb_jw_kv_str(&jw, "repeat", sb_repeat_mode_str(st->repeat));
    sb_jw_kv_bool(&jw, "shuffled", st->shuffled);

    sb_jw_key(&jw, "eq");
    sb_eq_config_write_json(&jw, &st->eq);

    sb_jw_kv_u64(&jw, "savedAtMs", st->saved_at_ms ? st->saved_at_ms : sb_now_ms());
    sb_jw_obj_end(&jw);

    bool ok = false;
    if (out.data) {
        ok = sb_write_atomic(path, out.data, out.len, 0600);
        if (!ok) {
            SB_WARN("persist", "failed to write %s", path);
        }
    }
    sb_buf_free(&out);
    return ok;
}

bool sb_persist_load(const char *data_dir, const char *expected_account_key,
                     sb_persisted_state_t *out) {
    if (!out) return false;
    sb_persisted_state_init(out);

    char path[SB_PATH_MAX];
    if (!persist_path(data_dir, path, sizeof(path))) return false;

    size_t raw_len = 0;
    char *raw = sb_read_file(path, SB_PERSIST_MAX_FILE_BYTES, &raw_len);
    if (!raw) return false;

    sb_arena_t arena;
    sb_arena_init(&arena, 8192);
    sb_json_t *root = sb_json_parse(&arena, raw, raw_len, NULL, 0);
    free(raw);
    if (!root || root->type != SB_JSON_OBJ) {
        sb_arena_free(&arena);
        return false;
    }

    uint64_t ver = 0;
    if (!sb_json_as_u64(sb_json_obj_get(root, "version"), &ver) || ver != SB_PERSIST_VERSION) {
        sb_arena_free(&arena);
        return false;
    }

    const char *acc_key = NULL;
    if (!sb_json_as_str(sb_json_obj_get(root, "accountKey"), &acc_key, NULL)) {
        acc_key = "";
    }
    if (expected_account_key && strcmp(acc_key, expected_account_key) != 0) {
        sb_arena_free(&arena);
        return false;
    }
    snprintf(out->account_key, sizeof(out->account_key), "%s", acc_key);

    const sb_json_t *qarr = sb_json_obj_get(root, "queue");
    if (qarr && qarr->type == SB_JSON_ARR) {
        size_t n = qarr->u.arr.len;
        if (n > SB_PERSIST_MAX_QUEUE) n = SB_PERSIST_MAX_QUEUE;
        for (size_t i = 0; i < n; i++) {
            sb_track_t t;
            if (sb_track_from_json(qarr->u.arr.items[i], &t)) {
                (void)sb_track_list_push_take(&out->queue, &t);
            }
        }
    }

    uint64_t idx_v = 0;
    if (sb_json_as_u64(sb_json_obj_get(root, "index"), &idx_v) && idx_v < out->queue.len) {
        out->has_index = true;
        out->index = (size_t)idx_v;
    } else if (out->queue.len > 0) {
        out->has_index = true;
        out->index = 0;
    }

    const char *cont = NULL;
    if (sb_json_as_str(sb_json_obj_get(root, "continuation"), &cont, NULL) && cont && cont[0]) {
        size_t n = strlen(cont);
        out->continuation = malloc(n + 1);
        if (out->continuation) memcpy(out->continuation, cont, n + 1);
    }

    double d = 0.0;
    if (sb_json_as_f64(sb_json_obj_get(root, "position"), &d) && isfinite(d) && d >= 0.0) {
        out->position = d;
    }
    if (sb_json_as_f64(sb_json_obj_get(root, "duration"), &d) && isfinite(d) && d >= 0.0) {
        out->duration = d;
    }

    uint64_t vol = 100;
    if (sb_json_as_u64(sb_json_obj_get(root, "volume"), &vol)) {
        out->volume = vol > 100 ? 100 : (uint8_t)vol;
    }
    bool b = false;
    if (sb_json_as_bool(sb_json_obj_get(root, "playing"), &b)) out->playing = b;
    if (sb_json_as_bool(sb_json_obj_get(root, "muted"), &b)) out->muted = b;
    if (sb_json_as_bool(sb_json_obj_get(root, "shuffled"), &b)) out->shuffled = b;

    const char *rep = NULL;
    if (sb_json_as_str(sb_json_obj_get(root, "repeat"), &rep, NULL) && rep) {
        (void)sb_repeat_mode_parse(rep, &out->repeat);
    }

    const sb_json_t *eq = sb_json_obj_get(root, "eq");
    if (eq && eq->type == SB_JSON_OBJ) {
        (void)sb_eq_config_from_json(eq, &out->eq);
    }

    uint64_t saved = 0;
    if (sb_json_as_u64(sb_json_obj_get(root, "savedAtMs"), &saved)) {
        out->saved_at_ms = saved;
    }

    sb_arena_free(&arena);
    return true;
}

void sb_persist_clear(const char *data_dir) {
    char path[SB_PATH_MAX];
    if (persist_path(data_dir, path, sizeof(path))) {
        (void)unlink(path);
    }
}
