#include "app/cli.h"
#include "app/server.h"
#include "core/buf.h"
#include "core/config.h"
#include "core/error.h"
#include "core/json.h"
#include "core/log.h"
#include "core/loop.h"
#include "core/sha1.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static void test_buf_slice_arena(void) {
    sb_slice_t s = sb_slice_from("abcd", 4);
    uint8_t b = 0;
    assert(sb_slice_rem(&s) == 4);
    assert(sb_slice_peek(&s, &b) && b == 'a');
    assert(sb_slice_get_u8(&s, &b) && b == 'a');
    assert(sb_slice_skip(&s, 2));
    assert(!sb_slice_skip(&s, 2)); /* bounds-checked */
    assert(sb_slice_get_u8(&s, &b) && b == 'd');
    assert(sb_slice_eof(&s));
    assert(!sb_slice_get_u8(&s, &b));

    sb_buf_t buf;
    sb_buf_init(&buf);
    assert(sb_buf_append_str(&buf, "hello"));
    assert(sb_buf_append_ch(&buf, ' '));
    assert(sb_buf_appendf(&buf, "%d", 42));
    assert(strcmp(buf.data, "hello 42") == 0);
    assert(buf.len == 8);
    sb_buf_free(&buf);

    sb_arena_t arena;
    sb_arena_init(&arena, 256);
    for (int i = 0; i < 64; i++) {
        char *p = sb_arena_strndup(&arena, "swampbox", 8);
        assert(p && strcmp(p, "swampbox") == 0);
    }
    sb_arena_reset(&arena);
    char *q = sb_arena_strndup(&arena, "reset", 5);
    assert(q && strcmp(q, "reset") == 0);
    sb_arena_free(&arena);
}

static void test_sha1(void) {
    char hex[41];
    sb_sha1_hex((const uint8_t *)"", 0, hex);
    assert(strcmp(hex, "da39a3ee5e6b4b0d3255bfef95601890afd80709") == 0);

    sb_sha1_hex((const uint8_t *)"abc", 3, hex);
    assert(strcmp(hex, "a9993e364706816aba3e25717850c26c9cd0d89d") == 0);

    const char *long_vec = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sb_sha1_hex((const uint8_t *)long_vec, strlen(long_vec), hex);
    assert(strcmp(hex, "84983e441c3bd26ebaae4aa1f95129e5e54670f1") == 0);
}

static void test_config_and_files(void) {
    char dir[256];
    snprintf(dir, sizeof(dir), "/tmp/sb-c11-test-%d", (int)getpid());
    (void)sb_remove_tree(dir);

    assert(sb_mkdir_p(dir, 0700));
    char fpath[320];
    snprintf(fpath, sizeof(fpath), "%s/sub/secret.json", dir);
    assert(sb_write_atomic(fpath, "{\"k\":1}", 7, 0600));

    struct stat st;
    assert(stat(fpath, &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    size_t rlen = 0;
    char *raw = sb_read_file(fpath, 1024, &rlen);
    assert(raw && rlen == 7 && strcmp(raw, "{\"k\":1}") == 0);
    free(raw);

    char lpath[320];
    snprintf(lpath, sizeof(lpath), "%s/bridge.lock", dir);
    int fd1 = sb_flock_instance(lpath);
    assert(fd1 >= 0);
    int fd2 = sb_flock_instance(lpath);
    assert(fd2 < 0);
    close(fd1);

    assert(sb_remove_tree(dir));
}

static void test_json_parser_and_writer(void) {
    sb_arena_t arena;
    sb_arena_init(&arena, 4096);
    char err[128];

    const char *sample =
        "{\"id\":42,\"ok\":true,\"pi\":3.5,\"neg\":-7,\"nil\":null,"
        "\"emoji\":\"\\uD83D\\uDE80\\n\\t\\\"\",\"arr\":[10,{\"a/b\":\"~x\"}],"
        "\"dup\":\"first\",\"dup\":\"second\"}";
    sb_json_t *root = sb_json_parse(&arena, sample, strlen(sample), err, sizeof(err));
    assert(root && root->type == SB_JSON_OBJ);

    uint64_t id = 0;
    assert(sb_json_as_u64(sb_json_obj_get(root, "id"), &id) && id == 42);
    bool ok = false;
    assert(sb_json_as_bool(sb_json_obj_get(root, "ok"), &ok) && ok);
    double pi = 0;
    assert(sb_json_as_f64(sb_json_obj_get(root, "pi"), &pi) && pi == 3.5);
    int64_t neg = 0;
    assert(sb_json_as_i64(sb_json_obj_get(root, "neg"), &neg) && neg == -7);
    assert(strcmp(sb_json_str(sb_json_obj_get(root, "dup"), ""), "second") == 0);

    /* UTF-16 surrogate pair U+1F680 == F0 9F 9A 80 */
    const char *emoji = sb_json_str(sb_json_obj_get(root, "emoji"), "");
    assert(strcmp(emoji, "\xF0\x9F\x9A\x80\n\t\"") == 0);

    /* JSON pointer with RFC 6901 ~1 escape */
    const sb_json_t *nested = sb_json_ptr(root, "/arr/1/a~1b");
    assert(nested && strcmp(sb_json_str(nested, ""), "~x") == 0);

    /* Round-trip serialize + reparse */
    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, true);
    assert(sb_jw_value(&jw, root));
    sb_json_t *reparsed = sb_json_parse(&arena, out.data, out.len, err, sizeof(err));
    assert(reparsed && strcmp(sb_json_str(sb_json_ptr(reparsed, "/arr/1/a~1b"), ""), "~x") == 0);
    sb_buf_free(&out);

    /* Error cases must fail cleanly without leaks */
    assert(sb_json_parse(&arena, "{\"a\":1} trailing", 16, err, sizeof(err)) == NULL);
    assert(sb_json_parse(&arena, "\"unterminated", 13, err, sizeof(err)) == NULL);
    assert(sb_json_parse(&arena, "\"\\uD83D\"", 8, err, sizeof(err)) == NULL);
    assert(sb_json_parse(&arena, "\"\\uDC00\"", 8, err, sizeof(err)) == NULL);
    assert(sb_json_parse(&arena, "\"raw\nctl\"", 9, err, sizeof(err)) == NULL);

    /* Max depth rejection (> 64) */
    char deep[200];
    memset(deep, '[', 70);
    memset(deep + 70, ']', 70);
    deep[140] = '\0';
    assert(sb_json_parse(&arena, deep, 140, err, sizeof(err)) == NULL);

    sb_arena_free(&arena);
}

/* ---- Loop timer + wakeup test ---- */

typedef struct {
    sb_loop_t *loop;
    int ticks;
    int wakes;
} loop_ctx_t;

static void on_test_timer(sb_loop_t *loop, uint64_t id, void *ud) {
    (void)id;
    loop_ctx_t *ctx = ud;
    ctx->ticks++;
    if (ctx->ticks >= 2 && ctx->wakes >= 1) {
        sb_loop_stop(loop);
    }
}

static void on_test_wake(sb_loop_t *loop, void *ud) {
    loop_ctx_t *ctx = ud;
    ctx->wakes++;
    if (ctx->ticks >= 2 && ctx->wakes >= 1) {
        sb_loop_stop(loop);
    }
}

static void *waker_thread(void *arg) {
    sb_loop_t *loop = arg;
    usleep(15000);
    sb_loop_wakeup(loop);
    return NULL;
}

static void test_loop_timers_and_wakeup(void) {
    sb_loop_t *loop = sb_loop_new(false);
    assert(loop != NULL);
    loop_ctx_t ctx = { .loop = loop, .ticks = 0, .wakes = 0 };
    sb_loop_set_wakeup(loop, on_test_wake, &ctx);
    assert(sb_loop_add_timer(loop, 10, 10, on_test_timer, &ctx) > 0);

    pthread_t th;
    assert(pthread_create(&th, NULL, waker_thread, loop) == 0);
    assert(sb_loop_run(loop) == 0);
    pthread_join(th, NULL);

    assert(ctx.ticks >= 2);
    assert(ctx.wakes >= 1);
    sb_loop_free(loop);
}

/* ---- Server + Hyprland + CLI E2E test ---- */

typedef struct {
    sb_loop_t *loop;
    sb_server_t *srv;
    sb_paths_t paths;
    char hypr_sock[256];
    int hypr_listen_fd;
    size_t last_viz_count;
} srv_test_t;

static bool mock_rpc_handler(const char *op, const sb_json_t *args,
                             sb_buf_t *data_out, sb_err_t *err, void *ud) {
    srv_test_t *st = ud;
    if (strcmp(op, "ping") == 0) {
        const char *msg = sb_json_str(sb_json_obj_get(args, "msg"), "pong");
        sb_jw_t jw;
        sb_jw_init(&jw, data_out, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "reply", msg);
        sb_jw_obj_end(&jw);
        return true;
    }
    if (strcmp(op, "emit.test") == 0) {
        sb_server_broadcast(st->srv, "visualizer", "{\"bars\":[1,2]}");
        sb_server_broadcast(st->srv, "player", "{\"state\":\"playing\"}");
        sb_buf_append_str(data_out, "{\"sent\":true}");
        return true;
    }
    sb_err_set(err, SB_ERR_UNKNOWN_OP, "unknown op: %s", op);
    return false;
}

static void on_viz_change(size_t active, void *ud) {
    srv_test_t *st = ud;
    st->last_viz_count = active;
}

static void *server_thread_fn(void *arg) {
    srv_test_t *st = arg;
    (void)sb_loop_run(st->loop);
    return NULL;
}

static int connect_sock(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    assert(strlen(path) < sizeof(sa.sun_path));
    memcpy(sa.sun_path, path, strlen(path) + 1);
    assert(connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    return fd;
}

static void test_server_rpc_events_and_hypr(void) {
    srv_test_t st;
    memset(&st, 0, sizeof(st));
    st.hypr_listen_fd = -1;

    char root[200];
    snprintf(root, sizeof(root), "/tmp/sb-c11-srv-%d", (int)getpid());
    (void)sb_remove_tree(root);
    assert(sb_mkdir_p(root, 0700));

    snprintf(st.paths.data_dir, sizeof(st.paths.data_dir), "%s/data", root);
    snprintf(st.paths.cache_dir, sizeof(st.paths.cache_dir), "%s/cache", root);
    snprintf(st.paths.art_cache_dir, sizeof(st.paths.art_cache_dir), "%s/cache/art", root);
    snprintf(st.paths.offline_cache_dir, sizeof(st.paths.offline_cache_dir), "%s/cache/offline", root);
    snprintf(st.paths.runtime_dir, sizeof(st.paths.runtime_dir), "%s/run", root);
    snprintf(st.paths.socket_path, sizeof(st.paths.socket_path), "%s/run/bridge.sock", root);
    snprintf(st.paths.lock_path, sizeof(st.paths.lock_path), "%s/run/bridge.lock", root);
    snprintf(st.hypr_sock, sizeof(st.hypr_sock), "%s/hypr2.sock", root);

    /* Mock Hyprland .socket2.sock */
    st.hypr_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(st.hypr_listen_fd >= 0);
    struct sockaddr_un hsa;
    memset(&hsa, 0, sizeof(hsa));
    hsa.sun_family = AF_UNIX;
    assert(strlen(st.hypr_sock) < sizeof(hsa.sun_path));
    memcpy(hsa.sun_path, st.hypr_sock, strlen(st.hypr_sock) + 1);
    assert(bind(st.hypr_listen_fd, (struct sockaddr *)&hsa, sizeof(hsa)) == 0);
    assert(listen(st.hypr_listen_fd, 4) == 0);

    st.loop = sb_loop_new(false);
    assert(st.loop != NULL);
    sb_server_opts_t opts = {
        .on_rpc = mock_rpc_handler,
        .on_viz_change = on_viz_change,
        .ud = &st,
        .hypr_override_sock = st.hypr_sock
    };
    sb_err_t err;
    st.srv = sb_server_start(st.loop, &st.paths, &opts, &err);
    assert(st.srv != NULL);

    /* Verify socket permissions are 0600 */
    struct stat sst;
    assert(stat(st.paths.socket_path, &sst) == 0);
    assert((sst.st_mode & 0777) == 0600);

    pthread_t th;
    assert(pthread_create(&th, NULL, server_thread_fn, &st) == 0);

    /* Accept mock Hyprland watcher connection */
    int hypr_conn = accept(st.hypr_listen_fd, NULL, NULL);
    assert(hypr_conn >= 0);

    /* 1. Custom RPC round-trip */
    char cerr[256];
    char *r1 = sb_cli_rpc_raw(&st.paths, "ping", "{\"msg\":\"hello-c11\"}", cerr, sizeof(cerr));
    assert(r1 != NULL);
    assert(strstr(r1, "\"ok\":true") != NULL);
    assert(strstr(r1, "\"reply\":\"hello-c11\"") != NULL);
    free(r1);

    /* 2. Unknown op returns unknown-op error */
    char *r2 = sb_cli_rpc_raw(&st.paths, "does.not.exist", "{}", cerr, sizeof(cerr));
    assert(r2 != NULL);
    assert(strstr(r2, "\"ok\":false") != NULL);
    assert(strstr(r2, "\"error\":\"unknown-op\"") != NULL);
    free(r2);

    /* 3. Persistent subscriber tests: visualizer filter + Hyprland reload + oversized line */
    int cfd = connect_sock(st.paths.socket_path);
    FILE *cfp = fdopen(dup(cfd), "r");
    assert(cfp != NULL);

    /* Subscribe to visualizer */
    const char *sub_req = "{\"id\":7,\"op\":\"visualizer.subscribe\",\"args\":{\"enabled\":true}}\n";
    assert(write(cfd, sub_req, strlen(sub_req)) == (ssize_t)strlen(sub_req));
    char *line = NULL;
    size_t lcap = 0;
    assert(getline(&line, &lcap, cfp) > 0);
    assert(strstr(line, "\"subscribed\":true") != NULL);

    /* Trigger emit.test -> subscriber must receive BOTH visualizer and player events */
    char *r3 = sb_cli_rpc_raw(&st.paths, "emit.test", "{}", cerr, sizeof(cerr));
    assert(r3 != NULL);
    free(r3);
    assert(getline(&line, &lcap, cfp) > 0);
    assert(strstr(line, "\"event\":\"visualizer\"") != NULL);
    assert(getline(&line, &lcap, cfp) > 0);
    assert(strstr(line, "\"event\":\"player\"") != NULL);

    /* Send configreloaded>> over mock Hyprland socket2 -> subscriber gets hypr.reloaded */
    const char *hmsg = "configreloaded>>\n";
    assert(write(hypr_conn, hmsg, strlen(hmsg)) == (ssize_t)strlen(hmsg));
    assert(getline(&line, &lcap, cfp) > 0);
    assert(strstr(line, "\"event\":\"hypr.reloaded\"") != NULL);

    /* Send malformed JSON -> bad-args error, socket remains usable */
    const char *bad_json = "{not valid json\n";
    assert(write(cfd, bad_json, strlen(bad_json)) == (ssize_t)strlen(bad_json));
    assert(getline(&line, &lcap, cfp) > 0);
    assert(strstr(line, "\"error\":\"bad-args\"") != NULL);

    /* Send oversized (> 1 MiB) line -> rejected cleanly with bad-args */
    size_t big_len = SB_MAX_RPC_LINE_BYTES + 64;
    char *big = malloc(big_len + 2);
    assert(big != NULL);
    memset(big, 'x', big_len);
    big[big_len] = '\n';
    big[big_len + 1] = '\0';
    size_t sent = 0;
    while (sent < big_len + 1) {
        ssize_t w = write(cfd, big + sent, (big_len + 1) - sent);
        assert(w > 0);
        sent += (size_t)w;
    }
    free(big);
    assert(getline(&line, &lcap, cfp) > 0);
    assert(strstr(line, "exceeds 1 MiB") != NULL);

    free(line);
    fclose(cfp);
    close(cfd);

    /* 4. bridge.quit shuts down server cleanly */
    char *rq = sb_cli_rpc_raw(&st.paths, "bridge.quit", "{}", cerr, sizeof(cerr));
    assert(rq != NULL);
    assert(strstr(rq, "\"quitting\":true") != NULL);
    free(rq);

    pthread_join(th, NULL);
    close(hypr_conn);
    close(st.hypr_listen_fd);
    sb_server_free(st.srv);
    sb_loop_free(st.loop);
    assert(st.last_viz_count == 0);
    assert(sb_remove_tree(root));
}

int main(void) {
    sb_log_set_level(SB_LOG_WARN);
    test_buf_slice_arena();
    test_sha1();
    test_config_and_files();
    test_json_parser_and_writer();
    test_loop_timers_and_wakeup();
    test_server_rpc_events_and_hypr();
    printf("test_phase1: ALL PASSED\n");
    return 0;
}
