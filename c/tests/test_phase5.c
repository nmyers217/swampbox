#include "app/cli.h"
#include "app/engine.h"
#include "app/offline.h"
#include "app/persist.h"
#include "app/queue.h"
#include "app/server.h"
#include "core/buf.h"
#include "core/config.h"
#include "core/json.h"
#include "core/log.h"
#include "core/loop.h"
#include "desktop/mpris.h"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void make_track(sb_track_t *t, const char *vid, const char *title) {
    assert(sb_track_minimal(t, vid, "", ""));
    free(t->title);
    t->title = strdup(title);
    t->duration = 180.0;
    assert(sb_track_add_artist(t, "Test Artist", "UC123"));
}

/* ---- 1. Queue operations (exact parity with queue.rs) ---- */
static void test_queue_ops(void) {
    sb_queue_t q;
    sb_queue_init(&q);
    assert(sb_queue_json_index(&q) == -1);

    sb_track_list_t batch;
    sb_track_list_init(&batch);
    const char *vids[] = { "vid000001", "vid000002", "vid000003", "vid000004" };
    for (int i = 0; i < 4; i++) {
        sb_track_t t;
        make_track(&t, vids[i], vids[i]);
        assert(sb_track_list_push_take(&batch, &t));
    }
    assert(sb_queue_add(&q, &batch, SB_QADD_END) == 4);
    q.has_index = true;
    q.index = 1; /* vid000002 */

    /* Add next inserts right after index 1 (at index 2) */
    sb_track_list_init(&batch);
    sb_track_t tn;
    make_track(&tn, "vid_next1", "Next");
    assert(sb_track_list_push_take(&batch, &tn));
    assert(sb_queue_add(&q, &batch, SB_QADD_NEXT) == 1);
    assert(q.items.len == 5);
    assert(strcmp(q.items.items[2].video_id, "vid_next1") == 0);

    /* Move index 4 to index 0 -> current index shifts from 1 to 2 */
    bool moved = false;
    sb_err_t err;
    assert(sb_queue_move(&q, 4, 0, &moved, &err));
    assert(moved);
    assert(q.index == 2);
    assert(strcmp(sb_queue_current_video_id(&q), "vid000002") == 0);

    /* Remove index 0 -> current index shifts from 2 to 1 */
    assert(sb_queue_remove(&q, 0, &err));
    assert(q.index == 1);
    assert(strcmp(sb_queue_current_video_id(&q), "vid000002") == 0);

    /* Next track target across repeat modes */
    size_t nidx = 0;
    const char *nvid = NULL;
    q.index = q.items.len - 1;
    assert(!sb_queue_next_track_target(&q, SB_REPEAT_NONE, &nidx, &nvid));
    assert(sb_queue_next_track_target(&q, SB_REPEAT_ALL, &nidx, &nvid) && nidx == 0);
    assert(sb_queue_next_track_target(&q, SB_REPEAT_ONE, &nidx, &nvid) && nidx == q.items.len - 1);

    /* Shuffle tail preserves 0..=index */
    q.index = 0;
    char head_vid[32];
    snprintf(head_vid, sizeof(head_vid), "%s", q.items.items[0].video_id);
    sb_queue_shuffle_tail(&q, 123456789ULL);
    assert(strcmp(q.items.items[0].video_id, head_vid) == 0);

    sb_queue_free(&q);
}

/* ---- 2. Playback persistence round-trip & accountKey gating ---- */
static void test_persistence(void) {
    char dir[256];
    snprintf(dir, sizeof(dir), "/tmp/sb-c11-p5-persist-%d", (int)getpid());
    (void)sb_remove_tree(dir);
    assert(sb_mkdir_p(dir, 0700));

    sb_persisted_state_t st;
    sb_persisted_state_init(&st);
    snprintf(st.account_key, sizeof(st.account_key), "true:10987654321");
    sb_track_t t;
    make_track(&t, "dQw4w9WgXcQ", "Never Gonna");
    assert(sb_track_list_push_take(&st.queue, &t));
    st.has_index = true;
    st.index = 0;
    st.position = 42.5;
    st.duration = 212.0;
    st.volume = 73;
    st.muted = true;
    st.repeat = SB_REPEAT_ALL;
    st.shuffled = true;
    st.eq.enabled = true;
    st.eq.preamp = -2.5;
    st.eq.bands[0] = 4.0;
    st.eq.loudness = true;

    assert(sb_persist_save(dir, &st));

    /* Check exact filename & 0600 permissions */
    char path[300];
    snprintf(path, sizeof(path), "%s/playback_state.json", dir);
    struct stat sst;
    assert(stat(path, &sst) == 0);
    assert((sst.st_mode & 0777) == 0600);

    /* Mismatched account key must reject restore */
    sb_persisted_state_t loaded;
    assert(!sb_persist_load(dir, "false:", &loaded));
    sb_persisted_state_free(&loaded);

    /* Matching account key restores all fields */
    assert(sb_persist_load(dir, "true:10987654321", &loaded));
    assert(loaded.queue.len == 1);
    assert(strcmp(loaded.queue.items[0].video_id, "dQw4w9WgXcQ") == 0);
    assert(loaded.has_index && loaded.index == 0);
    assert(fabs(loaded.position - 42.5) < 0.01);
    assert(loaded.volume == 73);
    assert(loaded.muted == true);
    assert(loaded.repeat == SB_REPEAT_ALL);
    assert(loaded.shuffled == true);
    assert(loaded.eq.enabled == true);
    assert(fabs(loaded.eq.bands[0] - 4.0) < 0.01);

    sb_persisted_state_free(&loaded);
    sb_persisted_state_free(&st);
    sb_persist_clear(dir);
    assert(stat(path, &sst) != 0);
    assert(sb_remove_tree(dir));
}

/* ---- 3. Offline store ref-counting, GC, file:// playable, & clear ---- */
static void test_offline_store(void) {
    char dir[256];
    snprintf(dir, sizeof(dir), "/tmp/sb-c11-p5-off-%d", (int)getpid());
    (void)sb_remove_tree(dir);
    assert(sb_mkdir_p(dir, 0700));

    char off_dir[300];
    snprintf(off_dir, sizeof(off_dir), "%s/offline", dir);
    sb_offline_t *st = sb_offline_new(off_dir, 100ULL * 1024ULL * 1024ULL, 2,
                                      NULL, NULL, NULL, NULL, NULL);
    assert(st != NULL);

    /* Seed 2 tracks on disk */
    char p1[350], p2[350];
    snprintf(p1, sizeof(p1), "%s/tracks/vid_shared1.webm", off_dir);
    snprintf(p2, sizeof(p2), "%s/tracks/vid_onlycol.webm", off_dir);
    assert(sb_write_atomic(p1, "fake-audio-1", 12, 0600));
    assert(sb_write_atomic(p2, "fake-audio-2", 12, 0600));

    sb_track_t t1, t2;
    make_track(&t1, "vid_shared1", "Shared Track");
    make_track(&t2, "vid_onlycol", "Collection Only");
    assert(sb_offline_seed_track_for_test(st, &t1, "vid_shared1.webm", 12,
                                          "audio/webm; codecs=\"opus\"", 251, true, -1.2, true));
    assert(sb_offline_seed_track_for_test(st, &t2, "vid_onlycol.webm", 12,
                                          "audio/webm; codecs=\"opus\"", 251, false, 0.0, false));
    sb_track_free(&t1);
    sb_track_free(&t2);

    char *tids[2] = { "vid_shared1", "vid_onlycol" };
    sb_offline_collection_t col;
    memset(&col, 0, sizeof(col));
    col.id = "liked";
    col.kind = "liked";
    col.title = "Liked Songs";
    col.playlist_id = "LM";
    col.track_ids = tids;
    col.track_id_count = 2;
    col.pinned_at_ms = sb_now_ms();
    assert(sb_offline_seed_collection_for_test(st, &col));

    /* Verify playable returns file:// URL */
    sb_resolved_stream_t rs;
    assert(sb_offline_get_playable(st, "vid_shared1", &rs));
    assert(strncmp(rs.url, "file://", 7) == 0);
    assert(rs.itag == 251);
    assert(rs.has_loudness_db && fabs(rs.loudness_db - (-1.2)) < 0.01);
    sb_resolved_stream_free(&rs);

    /* Unpin collection -> vid_shared1 survives (direct pin), vid_onlycol GC'd */
    sb_buf_t snap;
    sb_buf_init(&snap);
    sb_err_t err;
    assert(sb_offline_unpin_collection(st, "liked", &snap, &err));
    assert(access(p1, F_OK) == 0);
    assert(access(p2, F_OK) != 0);
    assert(sb_offline_is_cached(st, "vid_shared1"));
    assert(!sb_offline_is_cached(st, "vid_onlycol"));

    /* Unpin track -> vid_shared1 GC'd */
    assert(sb_offline_unpin_track(st, "vid_shared1", &snap, &err));
    assert(access(p1, F_OK) != 0);
    assert(!sb_offline_is_cached(st, "vid_shared1"));

    /* Re-seed and test reload from index.json + clear_all */
    assert(sb_write_atomic(p1, "fake-audio-1", 12, 0600));
    make_track(&t1, "vid_shared1", "Reloaded");
    assert(sb_offline_seed_track_for_test(st, &t1, "vid_shared1.webm", 12,
                                          "audio/webm", 251, false, 0.0, true));
    sb_track_free(&t1);
    sb_offline_free(st);

    st = sb_offline_new(off_dir, 100ULL * 1024ULL * 1024ULL, 2, NULL, NULL, NULL, NULL, NULL);
    assert(st != NULL);
    assert(sb_offline_is_cached(st, "vid_shared1"));
    assert(sb_offline_clear_all(st, &snap, &err));
    assert(access(p1, F_OK) != 0);
    assert(strstr(snap.data, "\"trackCount\":0") != NULL);

    sb_buf_free(&snap);
    sb_offline_free(st);
    assert(sb_remove_tree(dir));
}

/* ---- 4. MPRIS2 D-Bus address parsing & binary PropertiesChanged framing ---- */
static void test_mpris_wire(void) {
    char path[256];
    bool is_abs = false;
    assert(sb_mpris_parse_bus_addr("unix:path=/run/user/1000/bus", path, sizeof(path), &is_abs));
    assert(!is_abs);
    assert(strcmp(path, "/run/user/1000/bus") == 0);

    assert(sb_mpris_parse_bus_addr("unix:abstract=/tmp/dbus-abc%20123,guid=deadbeef", path, sizeof(path), &is_abs));
    assert(is_abs);
    assert(strcmp(path, "/tmp/dbus-abc 123") == 0);

    sb_mpris_state_t ms;
    memset(&ms, 0, sizeof(ms));
    ms.playing = true;
    ms.has_track = true;
    ms.video_id = "dQw4w9WgXcQ";
    ms.title = "Test Track";
    ms.album = "Test Album";
    ms.duration_secs = 212.0;
    ms.volume = 80;
    ms.loop_status = "None";

    sb_buf_t wire;
    sb_buf_init(&wire);
    assert(sb_mpris_build_test_properties_changed(&ms, &wire));
    assert(wire.data[0] == 'l');
    assert(wire.data[1] == 4); /* SIGNAL */
    assert(wire.data[3] == 1); /* protocol v1 */
    assert(wire.len > 64);
    sb_buf_free(&wire);
}

/* ---- 5. Full Engine + Server live socket RPC smoke test ---- */
typedef struct {
    sb_loop_t *loop;
} loop_ctx_t;

static void *run_loop_thread(void *arg) {
    loop_ctx_t *c = arg;
    (void)sb_loop_run(c->loop);
    return NULL;
}

static void test_engine_rpc_smoke(void) {
    char root[256];
    snprintf(root, sizeof(root), "/tmp/sb-c11-p5-eng-%d", (int)getpid());
    (void)sb_remove_tree(root);
    assert(sb_mkdir_p(root, 0700));

    sb_paths_t paths;
    memset(&paths, 0, sizeof(paths));
    snprintf(paths.data_dir, sizeof(paths.data_dir), "%s/data", root);
    snprintf(paths.cache_dir, sizeof(paths.cache_dir), "%s/cache", root);
    snprintf(paths.art_cache_dir, sizeof(paths.art_cache_dir), "%s/cache/art", root);
    snprintf(paths.offline_cache_dir, sizeof(paths.offline_cache_dir), "%s/cache/offline", root);
    snprintf(paths.runtime_dir, sizeof(paths.runtime_dir), "%s/run", root);
    snprintf(paths.socket_path, sizeof(paths.socket_path), "%s/run/bridge.sock", root);
    snprintf(paths.lock_path, sizeof(paths.lock_path), "%s/run/bridge.lock", root);

    sb_tuning_t tuning;
    sb_tuning_from_env(&tuning);

    sb_loop_t *loop = sb_loop_new(false);
    assert(loop != NULL);

    sb_err_t err;
    sb_engine_t *eng = sb_engine_new(loop, &paths, &tuning, &err);
    assert(eng != NULL);
    sb_engine_set_mpris_enabled(eng, false);

    sb_server_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.on_rpc_async = sb_engine_on_rpc;
    opts.on_viz_change = sb_engine_on_viz_change;
    opts.ud = eng;
    sb_server_t *srv = sb_server_start(loop, &paths, &opts, &err);
    assert(srv != NULL);
    sb_engine_attach_server(eng, srv);

    loop_ctx_t lctx = { .loop = loop };
    pthread_t th;
    assert(pthread_create(&th, NULL, run_loop_thread, &lctx) == 0);

    char cerr[256];

    /* hello */
    char *r = sb_cli_rpc_raw(&paths, "hello", "{}", cerr, sizeof(cerr));
    assert(r != NULL);
    assert(strstr(r, "\"ok\":true") != NULL);
    assert(strstr(r, "\"artBaseUrl\":\"http://127.0.0.1:") != NULL);
    assert(strstr(r, "\"status\":\"stopped\"") != NULL);
    free(r);

    /* start.set */
    r = sb_cli_rpc_raw(&paths, "start.set", "{\"startVolume\":65,\"crossfadeSecs\":4,\"trimSilence\":true,\"offlineMaxMb\":512}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"saved\":true") != NULL);
    free(r);

    /* engine.start */
    r = sb_cli_rpc_raw(&paths, "engine.start", "{}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"status\":\"ready\"") != NULL);
    free(r);

    /* state, volume, mute, repeat, eq.set, offline.status */
    r = sb_cli_rpc_raw(&paths, "volume", "{\"level\":55}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"volume\":55") != NULL);
    free(r);

    r = sb_cli_rpc_raw(&paths, "mute", "{\"muted\":true}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"muted\":true") != NULL);
    free(r);

    r = sb_cli_rpc_raw(&paths, "repeat", "{\"mode\":\"ALL\"}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"repeat\":\"ALL\"") != NULL);
    free(r);

    r = sb_cli_rpc_raw(&paths, "eq.set", "{\"enabled\":true,\"preamp\":20,\"loudness\":true,\"bands\":[0,1,2,3,4,5,6,7,8,99]}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"applied\":true") != NULL);
    free(r);

    r = sb_cli_rpc_raw(&paths, "offline.status", "{}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"trackCount\":0") != NULL);
    free(r);

    /* Signed-out guard on like/library */
    r = sb_cli_rpc_raw(&paths, "library", "{\"section\":\"songs\"}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"error\":\"not-signed-in\"") != NULL);
    free(r);

    /* Validation guard on bad sink / bad videoId */
    r = sb_cli_rpc_raw(&paths, "audio.move", "{\"sink\":\"bad;rm\"}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"error\":\"bad-args\"") != NULL);
    free(r);

    r = sb_cli_rpc_raw(&paths, "lyrics", "{\"videoId\":\"../etc\"}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"error\":\"bad-args\"") != NULL);
    free(r);

    /* engine.stop + bridge.quit */
    r = sb_cli_rpc_raw(&paths, "engine.stop", "{}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"stopped\":true") != NULL);
    free(r);

    r = sb_cli_rpc_raw(&paths, "bridge.quit", "{}", cerr, sizeof(cerr));
    assert(r != NULL && strstr(r, "\"quitting\":true") != NULL);
    free(r);

    pthread_join(th, NULL);
    sb_engine_stop_sync(eng);
    sb_server_free(srv);
    sb_engine_free(eng);
    sb_loop_free(loop);
    assert(sb_remove_tree(root));
}

int main(void) {
    sb_log_set_level(SB_LOG_WARN);
    test_queue_ops();
    test_persistence();
    test_offline_store();
    test_mpris_wire();
    test_engine_rpc_smoke();
    printf("test_phase5: ALL PASSED\n");
    return 0;
}
