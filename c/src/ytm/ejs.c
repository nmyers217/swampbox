#include "ytm/ejs.h"

#include "core/json.h"
#include "core/log.h"
#include "core/sha1.h"
#include "ejs_assets.h"
#include "ytm/auth.h"
#include "ytm/qjs.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define PLAYER_META_TTL_SECS   (6ULL * 3600ULL)
#define WORKER_IDLE_TTL_SECS   30U
#define SUBPROC_IDLE_TTL_MS    10000
#define SUBPROC_MAX_FRAME      (32U * 1024U * 1024U)
#define WORKER_THREAD_STACK    (8U * 1024U * 1024U)
#define QJS_MAX_STACK          (4U * 1024U * 1024U)
#define QJS_MEMORY_LIMIT       (256U * 1024U * 1024U)
#define BOOTSTRAP_CHUNK_COUNT  5

static atomic_bool g_ejs_subproc_mode = false;

void sb_ejs_set_subprocess_mode(bool enabled) {
    atomic_store_explicit(&g_ejs_subproc_mode, enabled, memory_order_release);
}

static const uint8_t BYTECODE_MAGIC[8] = { 'S', 'B', 'Q', 'B', 'C', '0', '1', 0 };

static const char BOOTSTRAP_PRELUDE_JS[] =
    "if (typeof globalThis.console === 'undefined') {\n"
    "  const noop = () => {};\n"
    "  globalThis.console = { log: noop, warn: noop, error: noop, info: noop, debug: noop };\n"
    "}\n"
    "if (typeof globalThis.structuredClone === 'undefined') {\n"
    "  globalThis.structuredClone = function structuredClone(val) {\n"
    "    if (val === null || typeof val !== 'object') return val;\n"
    "    if (Array.isArray(val)) return val.map(structuredClone);\n"
    "    if (val instanceof RegExp) return new RegExp(val.source, val.flags);\n"
    "    if (val instanceof Date) return new Date(val.getTime());\n"
    "    const out = {};\n"
    "    for (const k of Object.keys(val)) out[k] = structuredClone(val[k]);\n"
    "    return out;\n"
    "  };\n"
    "}\n";

static const char BOOTSTRAP_WIRE_LIB_JS[] =
    "const __l = lib.lib || lib.default || lib;\n"
    "Object.assign(globalThis, __l);\n"
    "globalThis.require = (m) => __l[m];\n";

static const char BOOTSTRAP_HANDLER_JS[] =
    "const __jsc = jsc.default || jsc;\n"
    "let __preprocessed = '';\n"
    "globalThis.__swampbox_handle = function(rawReq) {\n"
    "  try {\n"
    "    const req = JSON.parse(rawReq);\n"
    "    if (req.op === 'preprocess') {\n"
    "      const res = __jsc({ type: 'player', player: req.player, requests: [], output_preprocessed: true });\n"
    "      if (res.type !== 'result' || !res.preprocessed_player) {\n"
    "        return JSON.stringify({ ok: false, error: res.error || 'preprocess failed' });\n"
    "      }\n"
    "      __preprocessed = res.preprocessed_player;\n"
    "      return JSON.stringify({ ok: true, preprocessed: __preprocessed });\n"
    "    }\n"
    "    if (req.op === 'solve') {\n"
    "      if (typeof req.preprocessed === 'string' && req.preprocessed.length > 0) {\n"
    "        __preprocessed = req.preprocessed;\n"
    "      }\n"
    "      if (!__preprocessed) {\n"
    "        return JSON.stringify({ ok: false, error: 'no preprocessed player loaded' });\n"
    "      }\n"
    "      const requests = [];\n"
    "      if (req.n) requests.push({ type: 'n', challenges: [req.n] });\n"
    "      if (req.sig) requests.push({ type: 'sig', challenges: [req.sig] });\n"
    "      const res = __jsc({ type: 'preprocessed', preprocessed_player: __preprocessed, requests });\n"
    "      if (res.type !== 'result') {\n"
    "        return JSON.stringify({ ok: false, error: res.error || 'solve failed' });\n"
    "      }\n"
    "      let outN = null, outSig = null;\n"
    "      for (const item of (res.responses || [])) {\n"
    "        if (item.type === 'result' && item.data) {\n"
    "          if (req.n && item.data[req.n]) outN = item.data[req.n];\n"
    "          if (req.sig && item.data[req.sig]) outSig = item.data[req.sig];\n"
    "        } else if (item.type === 'error') {\n"
    "          return JSON.stringify({ ok: false, error: item.error || 'challenge error' });\n"
    "        }\n"
    "      }\n"
    "      return JSON.stringify({ ok: true, n: outN, sig: outSig });\n"
    "    }\n"
    "    return JSON.stringify({ ok: false, error: 'unknown op' });\n"
    "  } catch (err) {\n"
    "    return JSON.stringify({ ok: false, error: err && err.message ? err.message : String(err) });\n"
    "  }\n"
    "};\n";

typedef enum {
    JOB_PREPROCESS = 1,
    JOB_SOLVE = 2
} job_kind_t;

typedef struct ejs_job {
    job_kind_t kind;
    char cache_key[64];
    const char *player_js;          /* borrowed for JOB_PREPROCESS */
    size_t player_js_len;
    char preprocessed_path[SB_PATH_MAX];
    const char *n_val;              /* borrowed for JOB_SOLVE */
    const char *sig_val;            /* borrowed for JOB_SOLVE */

    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool done;
    bool ok;
    char *out_preprocessed;
    char *out_n;
    char *out_sig;
    sb_err_t err;

    struct ejs_job *next;
} ejs_job_t;

struct sb_ejs {
    char cache_dir[SB_PATH_MAX];

    pthread_mutex_t meta_mu;
    bool has_meta;
    sb_player_meta_t meta;
    uint64_t meta_checked_ms;

    pthread_mutex_t worker_mu;
    pthread_cond_t worker_cv;
    bool worker_running;
    bool worker_joinable;
    pthread_t worker_th;
    bool stopping;
    ejs_job_t *job_head;
    ejs_job_t *job_tail;

    /* Ephemeral QuickJS subprocess worker (keeps 20-30 MB JS heap & .text out of daemon) */
    pthread_mutex_t subproc_mu;
    pid_t subproc_pid;
    int subproc_in_fd;
    int subproc_out_fd;
};

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static bool path_join2(const char *dir, const char *name, char *out, size_t cap) {
    size_t dlen = strlen(dir);
    size_t nlen = strlen(name);
    if (dlen + 1 + nlen + 1 > cap) return false;
    memcpy(out, dir, dlen);
    out[dlen] = '/';
    memcpy(out + dlen + 1, name, nlen + 1);
    return true;
}

static bool is_regular_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint32_t get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool bytecode_cache_path(const char *cache_dir, char *out, size_t cap) {
    sb_buf_t mat;
    sb_buf_init(&mat);
    sb_buf_append_str(&mat, "qjs-c11-v1:");
    sb_buf_append(&mat, SB_EJS_LIB_GZ, SB_EJS_LIB_GZ_LEN);
    sb_buf_append(&mat, SB_EJS_CORE_GZ, SB_EJS_CORE_GZ_LEN);
    sb_buf_append_str(&mat, BOOTSTRAP_PRELUDE_JS);
    sb_buf_append_str(&mat, BOOTSTRAP_WIRE_LIB_JS);
    sb_buf_append_str(&mat, BOOTSTRAP_HANDLER_JS);

    char hex[41];
    sb_sha1_hex((const uint8_t *)(mat.data ? mat.data : ""), mat.len, hex);
    sb_buf_free(&mat);

    char fname[48];
    snprintf(fname, sizeof(fname), "solver-%.12s.qbc", hex);
    return path_join2(cache_dir, fname, out, cap);
}

static bool try_load_bytecode_bundle(sb_qjs_t *q, const char *path) {
    size_t len = 0;
    char *raw = sb_read_file(path, 16 * 1024 * 1024, &len);
    if (!raw) return false;

    bool ok = false;
    sb_slice_t s = sb_slice_from(raw, len);
    const uint8_t *hdr = NULL;
    if (sb_slice_take(&s, 12, &hdr) && memcmp(hdr, BYTECODE_MAGIC, 8) == 0 &&
        get_u32_le(hdr + 8) == BOOTSTRAP_CHUNK_COUNT) {
        const uint8_t *chunks[BOOTSTRAP_CHUNK_COUNT];
        size_t lens[BOOTSTRAP_CHUNK_COUNT];
        bool parsed = true;
        for (int i = 0; i < BOOTSTRAP_CHUNK_COUNT; i++) {
            const uint8_t *lb = NULL;
            if (!sb_slice_take(&s, 4, &lb)) { parsed = false; break; }
            uint32_t clen = get_u32_le(lb);
            if (!sb_slice_take(&s, clen, &chunks[i])) { parsed = false; break; }
            lens[i] = clen;
        }
        if (parsed && sb_slice_eof(&s)) {
            ok = true;
            for (int i = 0; i < BOOTSTRAP_CHUNK_COUNT; i++) {
                if (!sb_qjs_eval_bytecode(q, chunks[i], lens[i], NULL, 0)) {
                    ok = false;
                    break;
                }
            }
        }
    }
    free(raw);
    return ok;
}

static void save_bytecode_bundle(const char *cache_dir, const char *target,
                                 const sb_buf_t chunks[BOOTSTRAP_CHUNK_COUNT]) {
    if (!sb_mkdir_p(cache_dir, 0755)) return;
    sb_buf_t out;
    sb_buf_init(&out);
    sb_buf_append(&out, BYTECODE_MAGIC, 8);
    uint8_t cnt[4];
    put_u32_le(cnt, BOOTSTRAP_CHUNK_COUNT);
    sb_buf_append(&out, cnt, 4);
    for (int i = 0; i < BOOTSTRAP_CHUNK_COUNT; i++) {
        uint8_t lb[4];
        put_u32_le(lb, (uint32_t)chunks[i].len);
        sb_buf_append(&out, lb, 4);
        sb_buf_append(&out, chunks[i].data, chunks[i].len);
    }
    if (sb_write_atomic(target, out.data, out.len, 0644)) {
        /* Clean up stale solver-*.qbc files */
        const char *base = strrchr(target, '/');
        base = base ? base + 1 : target;
        DIR *d = opendir(cache_dir);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                size_t n = strlen(de->d_name);
                if (strncmp(de->d_name, "solver-", 7) == 0 && n > 4 &&
                    strcasecmp(de->d_name + n - 4, ".qbc") == 0 &&
                    strcmp(de->d_name, base) != 0) {
                    char old[SB_PATH_MAX];
                    if (path_join2(cache_dir, de->d_name, old, sizeof(old))) {
                        (void)unlink(old);
                    }
                }
            }
            closedir(d);
        }
    }
    sb_buf_free(&out);
}

static sb_qjs_t *boot_qjs_engine(const char *cache_dir, char *err_buf, size_t err_cap) {
    char qbc_path[SB_PATH_MAX] = { 0 };
    bool has_cache = (cache_dir && *cache_dir && bytecode_cache_path(cache_dir, qbc_path, sizeof(qbc_path)));

    if (has_cache && is_regular_file(qbc_path)) {
        sb_qjs_t *q = sb_qjs_new(QJS_MAX_STACK, QJS_MEMORY_LIMIT, err_buf, err_cap);
        if (!q) return NULL;
        if (try_load_bytecode_bundle(q, qbc_path)) {
            SB_DEBUG("ejs", "loaded QuickJS EJS solver from disk bytecode cache");
            return q;
        }
        sb_qjs_free(q);
        (void)unlink(qbc_path);
    }

    sb_qjs_t *q = sb_qjs_new(QJS_MAX_STACK, QJS_MEMORY_LIMIT, err_buf, err_cap);
    if (!q) return NULL;

    sb_buf_t lib_js, core_js;
    sb_buf_init(&lib_js);
    sb_buf_init(&core_js);
    if (!sb_gzip_decompress(SB_EJS_LIB_GZ, SB_EJS_LIB_GZ_LEN, 4 * 1024 * 1024, &lib_js, NULL) ||
        !sb_gzip_decompress(SB_EJS_CORE_GZ, SB_EJS_CORE_GZ_LEN, 4 * 1024 * 1024, &core_js, NULL)) {
        snprintf(err_buf, err_cap, "failed to decompress embedded EJS solver assets");
        sb_buf_free(&lib_js);
        sb_buf_free(&core_js);
        sb_qjs_free(q);
        return NULL;
    }

    const char *labels[BOOTSTRAP_CHUNK_COUNT] = {
        "prelude", "yt.solver.lib", "wire_lib", "yt.solver.core", "handler"
    };
    const char *srcs[BOOTSTRAP_CHUNK_COUNT] = {
        BOOTSTRAP_PRELUDE_JS, lib_js.data, BOOTSTRAP_WIRE_LIB_JS, core_js.data, BOOTSTRAP_HANDLER_JS
    };
    size_t slens[BOOTSTRAP_CHUNK_COUNT] = {
        sizeof(BOOTSTRAP_PRELUDE_JS) - 1, lib_js.len,
        sizeof(BOOTSTRAP_WIRE_LIB_JS) - 1, core_js.len,
        sizeof(BOOTSTRAP_HANDLER_JS) - 1
    };

    sb_buf_t compiled[BOOTSTRAP_CHUNK_COUNT];
    for (int i = 0; i < BOOTSTRAP_CHUNK_COUNT; i++) sb_buf_init(&compiled[i]);

    bool ok = true;
    for (int i = 0; i < BOOTSTRAP_CHUNK_COUNT; i++) {
        if (!sb_qjs_compile_bytecode(q, labels[i], srcs[i], slens[i], &compiled[i], err_buf, err_cap) ||
            !sb_qjs_eval_bytecode(q, (const uint8_t *)compiled[i].data, compiled[i].len, err_buf, err_cap)) {
            ok = false;
            break;
        }
    }

    sb_buf_free(&lib_js);
    sb_buf_free(&core_js);

    if (ok && has_cache) {
        save_bytecode_bundle(cache_dir, qbc_path, compiled);
    }
    for (int i = 0; i < BOOTSTRAP_CHUNK_COUNT; i++) sb_buf_free(&compiled[i]);

    if (!ok) {
        sb_qjs_free(q);
        return NULL;
    }
    return q;
}

static void run_single_job(sb_qjs_t *q, char loaded_key[64], ejs_job_t *job) {
    sb_buf_t req_json, resp_json;
    sb_buf_init(&req_json);
    sb_buf_init(&resp_json);
    sb_jw_t jw;
    sb_jw_init(&jw, &req_json, false);

    char *disk_pre = NULL;
    if (job->kind == JOB_PREPROCESS) {
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "op", "preprocess");
        sb_jw_key(&jw, "player");
        sb_jw_strn(&jw, job->player_js, job->player_js_len);
        sb_jw_obj_end(&jw);
    } else {
        size_t pre_len = 0;
        if (strcmp(loaded_key, job->cache_key) != 0) {
            disk_pre = sb_read_file(job->preprocessed_path, 8 * 1024 * 1024, &pre_len);
            if (!disk_pre) {
                sb_err_set(&job->err, SB_ERR_AUDIO_FAILED, "read preprocessed player failed");
                goto done;
            }
        }
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "op", "solve");
        if (disk_pre) {
            sb_jw_key(&jw, "preprocessed");
            sb_jw_strn(&jw, disk_pre, pre_len);
        } else {
            sb_jw_kv_null(&jw, "preprocessed");
        }
        if (job->n_val) sb_jw_kv_str(&jw, "n", job->n_val);
        else sb_jw_kv_null(&jw, "n");
        if (job->sig_val) sb_jw_kv_str(&jw, "sig", job->sig_val);
        else sb_jw_kv_null(&jw, "sig");
        sb_jw_obj_end(&jw);
    }

    char qerr[256] = { 0 };
    if (!sb_qjs_call_global_str(q, "__swampbox_handle", req_json.data, req_json.len,
                                &resp_json, qerr, sizeof(qerr))) {
        sb_err_set(&job->err, SB_ERR_AUDIO_FAILED, "quickjs call: %s", qerr);
        goto done;
    }

    sb_arena_t arena;
    sb_arena_init(&arena, 16384);
    sb_json_t *parsed = sb_json_parse(&arena, resp_json.data, resp_json.len, NULL, 0);
    bool j_ok = false;
    if (!parsed || !sb_json_as_bool(sb_json_obj_get(parsed, "ok"), &j_ok) || !j_ok) {
        const char *msg = parsed ? sb_json_str(sb_json_obj_get(parsed, "error"), "ejs solve failed")
                                 : "invalid ejs response json";
        sb_err_set(&job->err, SB_ERR_AUDIO_FAILED, "%s", msg);
        sb_arena_free(&arena);
        goto done;
    }

    if (job->kind == JOB_PREPROCESS) {
        const char *pre = NULL;
        size_t plen = 0;
        if (sb_json_as_str(sb_json_obj_get(parsed, "preprocessed"), &pre, &plen) && plen > 0) {
            job->out_preprocessed = malloc(plen + 1);
            if (job->out_preprocessed) {
                memcpy(job->out_preprocessed, pre, plen);
                job->out_preprocessed[plen] = '\0';
                job->ok = true;
                snprintf(loaded_key, 64, "%s", job->cache_key);
            }
        } else {
            sb_err_set(&job->err, SB_ERR_AUDIO_FAILED, "ejs preprocess returned empty output");
        }
    } else {
        const char *on = NULL, *os = NULL;
        if (sb_json_as_str(sb_json_obj_get(parsed, "n"), &on, NULL) && on && *on) {
            job->out_n = xstrdup(on);
        }
        if (sb_json_as_str(sb_json_obj_get(parsed, "sig"), &os, NULL) && os && *os) {
            job->out_sig = xstrdup(os);
        }
        job->ok = true;
        snprintf(loaded_key, 64, "%s", job->cache_key);
    }
    sb_arena_free(&arena);

done:
    free(disk_pre);
    sb_buf_free(&req_json);
    sb_buf_free(&resp_json);
    sb_qjs_run_gc(q);
    sb_trim_heap();
}

static void *ejs_worker_main(void *arg) {
    sb_ejs_t *ejs = (sb_ejs_t *)arg;
    char boot_err[256] = { 0 };
    sb_qjs_t *q = boot_qjs_engine(ejs->cache_dir, boot_err, sizeof(boot_err));
    char loaded_key[64] = { 0 };

    for (;;) {
        pthread_mutex_lock(&ejs->worker_mu);
        while (!ejs->job_head && !ejs->stopping) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += WORKER_IDLE_TTL_SECS;
            int rc = pthread_cond_timedwait(&ejs->worker_cv, &ejs->worker_mu, &ts);
            if (rc == ETIMEDOUT && !ejs->job_head) {
                break;
            }
        }
        ejs_job_t *job = ejs->job_head;
        if (job) {
            ejs->job_head = job->next;
            if (!ejs->job_head) ejs->job_tail = NULL;
            job->next = NULL;
        }
        bool should_exit = (!job);
        if (should_exit) {
            ejs->worker_running = false;
        }
        pthread_mutex_unlock(&ejs->worker_mu);

        if (should_exit) break;

        if (!q) {
            sb_err_set(&job->err, SB_ERR_AUDIO_FAILED, "quickjs init: %s", boot_err);
        } else {
            run_single_job(q, loaded_key, job);
        }

        pthread_mutex_lock(&job->mu);
        job->done = true;
        pthread_cond_signal(&job->cv);
        pthread_mutex_unlock(&job->mu);
    }

    sb_qjs_free(q);
    sb_trim_heap();
    SB_DEBUG("ejs", "QuickJS EJS worker idle-exited (0 MB JS heap)");
    return NULL;
}

/* ---------- Subprocess QuickJS EJS Worker (Framed Pipe IPC) ---------- */

static bool fd_write_all_deadline(int fd, const void *buf, size_t len, uint64_t deadline_ms) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = sb_monotonic_ms();
            if (deadline_ms > 0 && now >= deadline_ms) return false;
            int wait_ms = deadline_ms > 0 ? (int)((deadline_ms - now) > 1000 ? 1000 : (deadline_ms - now)) : 1000;
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int rc = poll(&pfd, 1, wait_ms);
            if (rc > 0 && !(pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) continue;
            if (rc == 0) continue;
            return false;
        }
        return false;
    }
    return true;
}

static bool fd_read_exact_deadline(int fd, void *buf, size_t len, uint64_t deadline_ms, bool *out_eof) {
    if (out_eof) *out_eof = false;
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n == 0) {
            if (out_eof) *out_eof = true;
            return false;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            uint64_t now = sb_monotonic_ms();
            if (deadline_ms > 0 && now >= deadline_ms) return false;
            int wait_ms = deadline_ms > 0 ? (int)((deadline_ms - now) > 1000 ? 1000 : (deadline_ms - now)) : 1000;
            struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
            int rc = poll(&pfd, 1, wait_ms);
            if (rc > 0) {
                if (pfd.revents & POLLIN) continue;
                if (pfd.revents & POLLHUP) {
                    if (out_eof) *out_eof = true;
                    return false;
                }
                return false;
            }
            if (rc == 0) continue;
            return false;
        }
        return false;
    }
    return true;
}

static bool write_frame(int fd, const void *data, size_t len, uint64_t deadline_ms) {
    if (len == 0 || len > SUBPROC_MAX_FRAME) return false;
    uint8_t hdr[4];
    put_u32_le(hdr, (uint32_t)len);
    return fd_write_all_deadline(fd, hdr, 4, deadline_ms) &&
           fd_write_all_deadline(fd, data, len, deadline_ms);
}

static bool read_frame(int fd, sb_buf_t *out, uint64_t deadline_ms, bool *out_eof) {
    sb_buf_clear(out);
    uint8_t hdr[4];
    if (!fd_read_exact_deadline(fd, hdr, 4, deadline_ms, out_eof)) return false;
    uint32_t len = get_u32_le(hdr);
    if (len == 0 || len > SUBPROC_MAX_FRAME) return false;
    if (!sb_buf_reserve(out, (size_t)len + 1)) return false;
    if (!fd_read_exact_deadline(fd, out->data, (size_t)len, deadline_ms, out_eof)) {
        sb_buf_clear(out);
        return false;
    }
    out->len = (size_t)len;
    out->data[out->len] = '\0';
    return true;
}

int sb_ejs_worker_main_stdio(const char *cache_dir) {
    signal(SIGPIPE, SIG_IGN);
    sb_log_init();

    char boot_err[256] = { 0 };
    sb_qjs_t *q = boot_qjs_engine(cache_dir ? cache_dir : "", boot_err, sizeof(boot_err));
    char loaded_key[64] = { 0 };

    sb_buf_t frame, resp;
    sb_buf_init(&frame);
    sb_buf_init(&resp);

    for (;;) {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, SUBPROC_IDLE_TTL_MS);
        if (rc <= 0) {
            if (rc < 0 && errno == EINTR) continue;
            break; /* idle timeout -> exit & return 100% of QuickJS RAM to OS */
        }
        if (!(pfd.revents & POLLIN)) break;

        bool eof = false;
        if (!read_frame(STDIN_FILENO, &frame, 0, &eof)) break;

        sb_buf_clear(&resp);
        sb_jw_t jw;
        sb_jw_init(&jw, &resp, false);

        if (!q) {
            sb_jw_obj_begin(&jw);
            sb_jw_kv_bool(&jw, "ok", false);
            sb_jw_kv_str(&jw, "error", boot_err[0] ? boot_err : "quickjs init failed");
            sb_jw_obj_end(&jw);
            (void)write_frame(STDOUT_FILENO, resp.data, resp.len, 0);
            continue;
        }

        sb_arena_t arena;
        sb_arena_init(&arena, 16384);
        sb_json_t *req = sb_json_parse(&arena, frame.data, frame.len, NULL, 0);
        const char *op = req ? sb_json_str(sb_json_obj_get(req, "op"), "") : "";
        const char *ck = req ? sb_json_str(sb_json_obj_get(req, "cache_key"), "") : "";

        ejs_job_t job;
        memset(&job, 0, sizeof(job));
        snprintf(job.cache_key, sizeof(job.cache_key), "%s", ck);

        if (strcmp(op, "preprocess") == 0) {
            const char *pjs = NULL;
            size_t plen = 0;
            job.kind = JOB_PREPROCESS;
            if (sb_json_as_str(sb_json_obj_get(req, "player"), &pjs, &plen) && pjs && plen > 0) {
                job.player_js = pjs;
                job.player_js_len = plen;
                run_single_job(q, loaded_key, &job);
            } else {
                sb_err_set(&job.err, SB_ERR_AUDIO_FAILED, "missing player js");
            }
        } else if (strcmp(op, "solve") == 0) {
            const char *ppath = sb_json_str(sb_json_obj_get(req, "preprocessed_path"), "");
            const char *nv = NULL;
            const char *sv = NULL;
            (void)sb_json_as_str(sb_json_obj_get(req, "n"), &nv, NULL);
            (void)sb_json_as_str(sb_json_obj_get(req, "sig"), &sv, NULL);
            job.kind = JOB_SOLVE;
            snprintf(job.preprocessed_path, sizeof(job.preprocessed_path), "%s", ppath);
            job.n_val = (nv && *nv) ? nv : NULL;
            job.sig_val = (sv && *sv) ? sv : NULL;
            run_single_job(q, loaded_key, &job);
        } else {
            sb_err_set(&job.err, SB_ERR_AUDIO_FAILED, "unknown ejs worker op");
        }

        sb_jw_obj_begin(&jw);
        sb_jw_kv_bool(&jw, "ok", job.ok);
        if (job.ok) {
            if (job.kind == JOB_PREPROCESS && job.out_preprocessed) {
                sb_jw_kv_str(&jw, "preprocessed", job.out_preprocessed);
            } else {
                if (job.out_n) sb_jw_kv_str(&jw, "n", job.out_n);
                if (job.out_sig) sb_jw_kv_str(&jw, "sig", job.out_sig);
            }
        } else {
            sb_jw_kv_str(&jw, "error", job.err.message[0] ? job.err.message : "ejs failed");
        }
        sb_jw_obj_end(&jw);

        free(job.out_preprocessed);
        free(job.out_n);
        free(job.out_sig);
        sb_arena_free(&arena);

        if (!write_frame(STDOUT_FILENO, resp.data, resp.len, 0)) break;
    }

    sb_buf_free(&frame);
    sb_buf_free(&resp);
    sb_qjs_free(q);
    return 0;
}

static void subproc_close_locked(sb_ejs_t *ejs, bool force_kill) {
    if (ejs->subproc_in_fd >= 0) {
        close(ejs->subproc_in_fd);
        ejs->subproc_in_fd = -1;
    }
    if (ejs->subproc_out_fd >= 0) {
        close(ejs->subproc_out_fd);
        ejs->subproc_out_fd = -1;
    }
    if (ejs->subproc_pid > 0) {
        if (force_kill) {
            (void)kill(ejs->subproc_pid, SIGKILL);
        } else {
            /* Give the child up to 200ms to exit gracefully on stdin EOF before SIGKILL */
            int st = 0;
            bool reaped = false;
            for (int tries = 0; tries < 20; tries++) {
                pid_t wr = waitpid(ejs->subproc_pid, &st, WNOHANG);
                if (wr == ejs->subproc_pid || (wr < 0 && errno != EINTR)) {
                    reaped = true;
                    break;
                }
                usleep(10000);
            }
            if (reaped) {
                ejs->subproc_pid = -1;
                return;
            }
            (void)kill(ejs->subproc_pid, SIGKILL);
        }
        int status = 0;
        while (waitpid(ejs->subproc_pid, &status, 0) < 0 && errno == EINTR) {}
        ejs->subproc_pid = -1;
    }
}

void sb_ejs_reap_idle(sb_ejs_t *ejs) {
    if (!ejs) return;
    if (pthread_mutex_trylock(&ejs->subproc_mu) != 0) return;
    if (ejs->subproc_pid > 0) {
        int st = 0;
        if (waitpid(ejs->subproc_pid, &st, WNOHANG) != 0) {
            ejs->subproc_pid = -1;
            subproc_close_locked(ejs, false);
        }
    }
    pthread_mutex_unlock(&ejs->subproc_mu);
}

static bool subproc_spawn_locked(sb_ejs_t *ejs, sb_err_t *err) {
    subproc_close_locked(ejs, false);

    int p_in[2] = { -1, -1 };
    int p_out[2] = { -1, -1 };
    if (pipe2(p_in, O_CLOEXEC) != 0 || pipe2(p_out, O_CLOEXEC) != 0) {
        if (p_in[0] >= 0) close(p_in[0]);
        if (p_in[1] >= 0) close(p_in[1]);
        if (p_out[0] >= 0) close(p_out[0]);
        if (p_out[1] >= 0) close(p_out[1]);
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "ejs pipe2 failed: %s", strerror(errno));
        return false;
    }

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    (void)posix_spawn_file_actions_adddup2(&fa, p_in[0], STDIN_FILENO);
    (void)posix_spawn_file_actions_adddup2(&fa, p_out[1], STDOUT_FILENO);

    char *argv[] = { (char *)"/proc/self/exe", (char *)"__ejs-worker", ejs->cache_dir, NULL };
    pid_t pid = -1;
    int rc = posix_spawn(&pid, "/proc/self/exe", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);

    close(p_in[0]);
    close(p_out[1]);

    if (rc != 0) {
        close(p_in[1]);
        close(p_out[0]);
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "spawn __ejs-worker failed: %s", strerror(rc));
        return false;
    }

    (void)fcntl(p_in[1], F_SETFL, fcntl(p_in[1], F_GETFL, 0) | O_NONBLOCK);
    (void)fcntl(p_out[0], F_SETFL, fcntl(p_out[0], F_GETFL, 0) | O_NONBLOCK);

    ejs->subproc_pid = pid;
    ejs->subproc_in_fd = p_in[1];
    ejs->subproc_out_fd = p_out[0];
    SB_DEBUG("ejs", "spawned ephemeral QuickJS __ejs-worker (pid %d)", (int)pid);
    return true;
}

static bool dispatch_job_subproc(sb_ejs_t *ejs, ejs_job_t *job, uint32_t timeout_secs, sb_err_t *err) {
    sb_buf_t req_buf, resp_buf;
    sb_buf_init(&req_buf);
    sb_buf_init(&resp_buf);

    sb_jw_t jw;
    sb_jw_init(&jw, &req_buf, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "cache_key", job->cache_key);
    if (job->kind == JOB_PREPROCESS) {
        sb_jw_kv_str(&jw, "op", "preprocess");
        sb_jw_key(&jw, "player");
        sb_jw_strn(&jw, job->player_js, job->player_js_len);
    } else {
        sb_jw_kv_str(&jw, "op", "solve");
        sb_jw_kv_str(&jw, "preprocessed_path", job->preprocessed_path);
        if (job->n_val) sb_jw_kv_str(&jw, "n", job->n_val);
        if (job->sig_val) sb_jw_kv_str(&jw, "sig", job->sig_val);
    }
    sb_jw_obj_end(&jw);

    bool got_reply = false;
    uint64_t deadline = sb_monotonic_ms() + (uint64_t)timeout_secs * 1000ULL;

    pthread_mutex_lock(&ejs->subproc_mu);
    for (int attempt = 0; attempt < 2; attempt++) {
        bool reused = (ejs->subproc_pid > 0 && ejs->subproc_in_fd >= 0 && ejs->subproc_out_fd >= 0);
        if (reused) {
            /* Reap immediately if child already idle-exited */
            int st = 0;
            if (waitpid(ejs->subproc_pid, &st, WNOHANG) != 0) {
                ejs->subproc_pid = -1;
                subproc_close_locked(ejs, false);
                reused = false;
            }
        }
        if (!reused) {
            if (!subproc_spawn_locked(ejs, err)) {
                pthread_mutex_unlock(&ejs->subproc_mu);
                sb_buf_free(&req_buf);
                sb_buf_free(&resp_buf);
                return false;
            }
        }

        bool eof = false;
        if (write_frame(ejs->subproc_in_fd, req_buf.data, req_buf.len, deadline) &&
            read_frame(ejs->subproc_out_fd, &resp_buf, deadline, &eof)) {
            got_reply = true;
            break;
        }

        /* Child likely hit its 10s idle timeout right as we sent the request; respawn once */
        bool timed_out = (sb_monotonic_ms() >= deadline);
        subproc_close_locked(ejs, timed_out);
        if (!reused || timed_out) {
            sb_err_set(err, SB_ERR_AUDIO_FAILED,
                       timed_out ? "ejs worker timed out" : "ejs worker pipe error");
            break;
        }
    }
    pthread_mutex_unlock(&ejs->subproc_mu);
    sb_buf_free(&req_buf);

    if (!got_reply) {
        sb_buf_free(&resp_buf);
        return false;
    }

    sb_arena_t arena;
    sb_arena_init(&arena, 8192);
    sb_json_t *parsed = sb_json_parse(&arena, resp_buf.data, resp_buf.len, NULL, 0);
    bool j_ok = false;
    bool ok = false;
    if (!parsed || !sb_json_as_bool(sb_json_obj_get(parsed, "ok"), &j_ok) || !j_ok) {
        const char *msg = parsed ? sb_json_str(sb_json_obj_get(parsed, "error"), "ejs solve failed")
                                 : "invalid ejs worker response";
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "%s", msg);
    } else if (job->kind == JOB_PREPROCESS) {
        const char *pre = NULL;
        size_t plen = 0;
        if (sb_json_as_str(sb_json_obj_get(parsed, "preprocessed"), &pre, &plen) && plen > 0) {
            job->out_preprocessed = malloc(plen + 1);
            if (job->out_preprocessed) {
                memcpy(job->out_preprocessed, pre, plen);
                job->out_preprocessed[plen] = '\0';
                ok = true;
            }
        } else {
            sb_err_set(err, SB_ERR_AUDIO_FAILED, "ejs preprocess returned empty output");
        }
    } else {
        const char *on = NULL;
        const char *os = NULL;
        if (sb_json_as_str(sb_json_obj_get(parsed, "n"), &on, NULL) && on && *on) {
            job->out_n = xstrdup(on);
        }
        if (sb_json_as_str(sb_json_obj_get(parsed, "sig"), &os, NULL) && os && *os) {
            job->out_sig = xstrdup(os);
        }
        ok = true;
    }

    sb_arena_free(&arena);
    sb_buf_free(&resp_buf);
    return ok;
}

static bool dispatch_job(sb_ejs_t *ejs, ejs_job_t *job, uint32_t timeout_secs, sb_err_t *err) {
    if (atomic_load_explicit(&g_ejs_subproc_mode, memory_order_acquire)) {
        return dispatch_job_subproc(ejs, job, timeout_secs, err);
    }
    pthread_mutex_init(&job->mu, NULL);
    pthread_cond_init(&job->cv, NULL);

    pthread_mutex_lock(&ejs->worker_mu);
    if (ejs->stopping) {
        pthread_mutex_unlock(&ejs->worker_mu);
        pthread_cond_destroy(&job->cv);
        pthread_mutex_destroy(&job->mu);
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "ejs solver shutting down");
        return false;
    }

    if (!ejs->worker_running) {
        if (ejs->worker_joinable) {
            pthread_t old = ejs->worker_th;
            ejs->worker_joinable = false;
            pthread_mutex_unlock(&ejs->worker_mu);
            pthread_join(old, NULL);
            pthread_mutex_lock(&ejs->worker_mu);
        }
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, WORKER_THREAD_STACK);
        if (pthread_create(&ejs->worker_th, &attr, ejs_worker_main, ejs) != 0) {
            pthread_attr_destroy(&attr);
            pthread_mutex_unlock(&ejs->worker_mu);
            pthread_cond_destroy(&job->cv);
            pthread_mutex_destroy(&job->mu);
            sb_err_set(err, SB_ERR_AUDIO_FAILED, "spawn quickjs ejs thread failed");
            return false;
        }
        pthread_attr_destroy(&attr);
        ejs->worker_running = true;
        ejs->worker_joinable = true;
        SB_DEBUG("ejs", "spawned idle-exiting QuickJS EJS worker thread");
    }

    job->next = NULL;
    if (ejs->job_tail) ejs->job_tail->next = job;
    else ejs->job_head = job;
    ejs->job_tail = job;
    pthread_cond_signal(&ejs->worker_cv);
    pthread_mutex_unlock(&ejs->worker_mu);

    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += timeout_secs;

    pthread_mutex_lock(&job->mu);
    while (!job->done) {
        int rc = pthread_cond_timedwait(&job->cv, &job->mu, &dl);
        if (rc == ETIMEDOUT) break;
    }
    bool completed = job->done;
    pthread_mutex_unlock(&job->mu);

    if (!completed) {
        /* Wait until done so stack-allocated job isn't touched after return */
        pthread_mutex_lock(&job->mu);
        while (!job->done) pthread_cond_wait(&job->cv, &job->mu);
        pthread_mutex_unlock(&job->mu);
    }

    pthread_cond_destroy(&job->cv);
    pthread_mutex_destroy(&job->mu);

    if (!job->ok) {
        if (err) *err = job->err;
        return false;
    }
    return true;
}

sb_ejs_t *sb_ejs_new(const char *cache_dir) {
    sb_ejs_t *ejs = calloc(1, sizeof(*ejs));
    if (!ejs) return NULL;
    if (cache_dir && *cache_dir) {
        path_join2(cache_dir, "ejs", ejs->cache_dir, sizeof(ejs->cache_dir));
    }
    pthread_mutex_init(&ejs->meta_mu, NULL);
    pthread_mutex_init(&ejs->worker_mu, NULL);
    pthread_cond_init(&ejs->worker_cv, NULL);
    pthread_mutex_init(&ejs->subproc_mu, NULL);
    ejs->subproc_pid = -1;
    ejs->subproc_in_fd = -1;
    ejs->subproc_out_fd = -1;
    return ejs;
}

void sb_ejs_free(sb_ejs_t *ejs) {
    if (!ejs) return;
    pthread_mutex_lock(&ejs->subproc_mu);
    subproc_close_locked(ejs, false);
    pthread_mutex_unlock(&ejs->subproc_mu);
    pthread_mutex_destroy(&ejs->subproc_mu);

    pthread_mutex_lock(&ejs->worker_mu);
    ejs->stopping = true;
    pthread_cond_broadcast(&ejs->worker_cv);
    bool joinable = ejs->worker_joinable;
    pthread_t th = ejs->worker_th;
    ejs->worker_joinable = false;
    pthread_mutex_unlock(&ejs->worker_mu);

    if (joinable) {
        pthread_join(th, NULL);
    }

    pthread_cond_destroy(&ejs->worker_cv);
    pthread_mutex_destroy(&ejs->worker_mu);
    pthread_mutex_destroy(&ejs->meta_mu);
    free(ejs);
}

void sb_ejs_invalidate(sb_ejs_t *ejs) {
    if (!ejs) return;
    pthread_mutex_lock(&ejs->meta_mu);
    ejs->has_meta = false;
    pthread_mutex_unlock(&ejs->meta_mu);
    char latest[SB_PATH_MAX];
    if (path_join2(ejs->cache_dir, "latest.json", latest, sizeof(latest))) {
        (void)unlink(latest);
    }
}

static bool load_disk_latest(const char *cache_dir, sb_player_meta_t *out) {
    char path[SB_PATH_MAX];
    if (!path_join2(cache_dir, "latest.json", path, sizeof(path))) return false;
    size_t len = 0;
    char *raw = sb_read_file(path, 65536, &len);
    if (!raw) return false;

    bool ok = false;
    sb_arena_t arena;
    sb_arena_init(&arena, 4096);
    sb_json_t *v = sb_json_parse(&arena, raw, len, NULL, 0);
    if (v && v->type == SB_JSON_OBJ) {
        const char *jh = NULL;
        uint64_t sts = 0, saved_at = 0;
        if (sb_json_as_str(sb_json_obj_get(v, "js_hash"), &jh, NULL) && jh && *jh &&
            sb_json_as_u64(sb_json_obj_get(v, "sts"), &sts) &&
            sb_json_as_u64(sb_json_obj_get(v, "saved_at"), &saved_at)) {
            uint64_t now_secs = sb_now_ms() / 1000ULL;
            if (now_secs >= saved_at && (now_secs - saved_at) < PLAYER_META_TTL_SECS) {
                char pre_name[80];
                snprintf(pre_name, sizeof(pre_name), "%.63s.pre.js", jh);
                if (path_join2(cache_dir, pre_name, out->preprocessed_path, sizeof(out->preprocessed_path)) &&
                    is_regular_file(out->preprocessed_path)) {
                    snprintf(out->js_hash, sizeof(out->js_hash), "%s", jh);
                    out->sts = sts;
                    ok = true;
                }
            }
        }
    }
    sb_arena_free(&arena);
    free(raw);
    return ok;
}

static void save_disk_latest(const char *cache_dir, const sb_player_meta_t *meta) {
    char path[SB_PATH_MAX];
    if (!path_join2(cache_dir, "latest.json", path, sizeof(path))) return;
    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "js_hash", meta->js_hash);
    sb_jw_kv_u64(&jw, "sts", meta->sts);
    sb_jw_kv_u64(&jw, "saved_at", sb_now_ms() / 1000ULL);
    sb_jw_obj_end(&jw);
    (void)sb_write_atomic(path, out.data, out.len, 0644);
    sb_buf_free(&out);
}

bool sb_ejs_extract_js_url(const char *html, char *out, size_t out_cap) {
    if (!html || !out || out_cap == 0) return false;
    static const char *const NEEDLES[] = { "\"PLAYER_JS_URL\":\"", "\"jsUrl\":\"" };
    for (size_t i = 0; i < 2; i++) {
        const char *p = strstr(html, NEEDLES[i]);
        if (!p) continue;
        p += strlen(NEEDLES[i]);
        const char *end = strchr(p, '"');
        if (!end) continue;
        size_t o = 0;
        for (const char *c = p; c < end && o + 1 < out_cap; c++) {
            if (c[0] == '\\' && c + 1 < end && c[1] == '/') {
                out[o++] = '/';
                c++;
            } else {
                out[o++] = *c;
            }
        }
        out[o] = '\0';
        return o > 0;
    }
    return false;
}

void sb_ejs_extract_player_hash(const char *js_path, char *out, size_t out_cap) {
    const char *p = js_path ? strstr(js_path, "/s/player/") : NULL;
    if (p) {
        p += 10;
        const char *slash = strchr(p, '/');
        if (slash && slash > p) {
            size_t len = (size_t)(slash - p);
            bool valid = (len < out_cap);
            for (size_t i = 0; i < len && valid; i++) {
                if (!isalnum((unsigned char)p[i])) valid = false;
            }
            if (valid) {
                memcpy(out, p, len);
                out[len] = '\0';
                return;
            }
        }
    }
    snprintf(out, out_cap, "default");
}

bool sb_ejs_extract_sts(const char *base_js, uint64_t *out_sts) {
    if (!base_js || !out_sts) return false;
    const char *p = strstr(base_js, "signatureTimestamp:");
    if (!p) return false;
    p += 19;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!isdigit((unsigned char)*p)) return false;
    char *endp = NULL;
    unsigned long long v = strtoull(p, &endp, 10);
    if (endp == p) return false;
    *out_sts = (uint64_t)v;
    return true;
}

bool sb_ejs_ensure_player(sb_ejs_t *ejs, sb_http_t *http, const char *origin,
                          const char *cookies, sb_player_meta_t *out_meta, sb_err_t *err) {
    if (!ejs || !http || !out_meta) return false;
    const char *orig = (origin && *origin) ? origin : SB_YTM_ORIGIN;

    pthread_mutex_lock(&ejs->meta_mu);
    if (ejs->has_meta &&
        (sb_monotonic_ms() - ejs->meta_checked_ms) < (PLAYER_META_TTL_SECS * 1000ULL) &&
        is_regular_file(ejs->meta.preprocessed_path)) {
        *out_meta = ejs->meta;
        pthread_mutex_unlock(&ejs->meta_mu);
        return true;
    }
    pthread_mutex_unlock(&ejs->meta_mu);

    sb_player_meta_t disk_meta;
    memset(&disk_meta, 0, sizeof(disk_meta));
    if (load_disk_latest(ejs->cache_dir, &disk_meta)) {
        SB_DEBUG("ejs", "reusing disk player metadata %s (sts=%llu)",
                 disk_meta.js_hash, (unsigned long long)disk_meta.sts);
        pthread_mutex_lock(&ejs->meta_mu);
        ejs->meta = disk_meta;
        ejs->has_meta = true;
        ejs->meta_checked_ms = sb_monotonic_ms();
        pthread_mutex_unlock(&ejs->meta_mu);
        *out_meta = disk_meta;
        return true;
    }

    (void)sb_mkdir_p(ejs->cache_dir, 0755);

    char home_url[320];
    snprintf(home_url, sizeof(home_url), "%s/", orig);
    sb_hdr_builder_t hb;
    sb_hdr_builder_init(&hb);
    sb_hdr_builder_add(&hb, "User-Agent", SB_CHROME_UA);
    if (cookies && *cookies) sb_hdr_builder_add(&hb, "Cookie", cookies);

    sb_http_req_t req = {
        .method = "GET",
        .url = home_url,
        .headers = hb.items,
        .header_count = hb.count,
        .timeout_ms = 12000U,
        .accept_gzip = true,
    };
    sb_http_resp_t resp;
    bool ok = sb_http_send(http, &req, &resp);
    sb_hdr_builder_free(&hb);
    if (!ok || !sb_http_resp_is_success(&resp)) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "ytm html: %s", resp.error[0] ? resp.error : "http error");
        sb_http_resp_free(&resp);
        return false;
    }

    char js_path[512];
    bool found_js = sb_ejs_extract_js_url(resp.body.data ? resp.body.data : "", js_path, sizeof(js_path));
    sb_http_resp_free(&resp);
    if (!found_js) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "could not locate YouTube player JS URL");
        return false;
    }

    sb_player_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    sb_ejs_extract_player_hash(js_path, meta.js_hash, sizeof(meta.js_hash));

    char pre_name[80], sts_name[80], sts_path[SB_PATH_MAX];
    snprintf(pre_name, sizeof(pre_name), "%s.pre.js", meta.js_hash);
    snprintf(sts_name, sizeof(sts_name), "%s.sts", meta.js_hash);
    if (!path_join2(ejs->cache_dir, pre_name, meta.preprocessed_path, sizeof(meta.preprocessed_path)) ||
        !path_join2(ejs->cache_dir, sts_name, sts_path, sizeof(sts_path))) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "ejs cache path too long");
        return false;
    }

    if (is_regular_file(meta.preprocessed_path)) {
        size_t slen = 0;
        char *sraw = sb_read_file(sts_path, 64, &slen);
        if (sraw) {
            unsigned long long sv = strtoull(sraw, NULL, 10);
            free(sraw);
            if (sv > 0) {
                meta.sts = (uint64_t)sv;
                save_disk_latest(ejs->cache_dir, &meta);
                pthread_mutex_lock(&ejs->meta_mu);
                ejs->meta = meta;
                ejs->has_meta = true;
                ejs->meta_checked_ms = sb_monotonic_ms();
                pthread_mutex_unlock(&ejs->meta_mu);
                *out_meta = meta;
                return true;
            }
        }
    }

    char js_url[1024];
    if (strncmp(js_path, "http://", 7) == 0 || strncmp(js_path, "https://", 8) == 0) {
        snprintf(js_url, sizeof(js_url), "%s", js_path);
    } else {
        snprintf(js_url, sizeof(js_url), "%s%s", orig, js_path);
    }

    SB_INFO("ejs", "downloading YouTube player JS (%s) for one-time EJS preprocess", meta.js_hash);
    sb_http_hdr_t ua_hdr[1] = { { .name = "User-Agent", .value = (char *)SB_CHROME_UA } };
    sb_http_req_t js_req = {
        .method = "GET",
        .url = js_url,
        .headers = ua_hdr,
        .header_count = 1,
        .timeout_ms = 20000U,
        .accept_gzip = true,
    };
    if (!sb_http_send(http, &js_req, &resp) || !sb_http_resp_is_success(&resp)) {
        sb_err_set(err, SB_ERR_AUDIO_FAILED, "base.js http: %s", resp.error[0] ? resp.error : "http error");
        sb_http_resp_free(&resp);
        return false;
    }

    meta.sts = 20000;
    (void)sb_ejs_extract_sts(resp.body.data ? resp.body.data : "", &meta.sts);

    ejs_job_t job;
    memset(&job, 0, sizeof(job));
    job.kind = JOB_PREPROCESS;
    snprintf(job.cache_key, sizeof(job.cache_key), "%s", meta.js_hash);
    job.player_js = resp.body.data ? resp.body.data : "";
    job.player_js_len = resp.body.len;

    bool pre_ok = dispatch_job(ejs, &job, 45, err);
    sb_http_resp_free(&resp);
    if (!pre_ok || !job.out_preprocessed) {
        free(job.out_preprocessed);
        return false;
    }

    (void)sb_write_atomic(meta.preprocessed_path, job.out_preprocessed, strlen(job.out_preprocessed), 0644);
    free(job.out_preprocessed);

    char sts_buf[32];
    int sn = snprintf(sts_buf, sizeof(sts_buf), "%llu", (unsigned long long)meta.sts);
    if (sn > 0) (void)sb_write_atomic(sts_path, sts_buf, (size_t)sn, 0644);

    save_disk_latest(ejs->cache_dir, &meta);
    pthread_mutex_lock(&ejs->meta_mu);
    ejs->meta = meta;
    ejs->has_meta = true;
    ejs->meta_checked_ms = sb_monotonic_ms();
    pthread_mutex_unlock(&ejs->meta_mu);
    *out_meta = meta;
    return true;
}

bool sb_ejs_solve(sb_ejs_t *ejs, const sb_player_meta_t *meta,
                  const char *n_val, const char *sig_val,
                  char **out_n, char **out_sig, sb_err_t *err) {
    if (out_n) *out_n = NULL;
    if (out_sig) *out_sig = NULL;
    if (!n_val && !sig_val) return true;
    if (!ejs || !meta) return false;

    ejs_job_t job;
    memset(&job, 0, sizeof(job));
    job.kind = JOB_SOLVE;
    snprintf(job.cache_key, sizeof(job.cache_key), "%s", meta->js_hash);
    snprintf(job.preprocessed_path, sizeof(job.preprocessed_path), "%s", meta->preprocessed_path);
    job.n_val = n_val;
    job.sig_val = sig_val;

    if (!dispatch_job(ejs, &job, 20, err)) {
        free(job.out_n);
        free(job.out_sig);
        return false;
    }
    if (out_n) *out_n = job.out_n;
    else free(job.out_n);
    if (out_sig) *out_sig = job.out_sig;
    else free(job.out_sig);
    return true;
}
