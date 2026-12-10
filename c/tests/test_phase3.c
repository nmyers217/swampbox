#include "core/buf.h"
#include "core/config.h"
#include "core/json.h"
#include "core/model.h"
#include "ytm/ejs.h"
#include "ytm/parse.h"
#include "ytm/stream.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static sb_json_t *load_fixture(sb_arena_t *arena, const char *name) {
    char path[256];
    snprintf(path, sizeof(path), "../crates/swampbox-daemon/tests/fixtures/%s.json", name);
    size_t len = 0;
    char *raw = sb_read_file(path, 4 * 1024 * 1024, &len);
    assert(raw != NULL);
    sb_json_t *root = sb_json_parse(arena, raw, len, NULL, 0);
    free(raw);
    assert(root != NULL);
    return root;
}

static void test_golden_search(void) {
    sb_arena_t a1, a2;
    sb_arena_init(&a1, 32768);
    sb_arena_init(&a2, 32768);
    sb_json_t *fix = load_fixture(&a1, "search");

    sb_buf_t out;
    sb_buf_init(&out);
    assert(sb_parse_search(fix, false, &out));

    sb_json_t *p = sb_json_parse(&a2, out.data, out.len, NULL, 0);
    assert(p != NULL);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/top/kind"), ""), "artist") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/top/title"), ""), "Boards of Canada") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/top/browseId"), ""), "UC_boc_123") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/continuation"), ""), "CONT_SEARCH_PAGE_2") == 0);

    const sb_json_t *songs = sb_json_ptr(p, "/songs");
    assert(songs && songs->type == SB_JSON_ARR && songs->u.arr.len == 2);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/songs/0/videoId"), ""), "yT0gRc2c2wQ") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/songs/0/title"), ""), "Roygbiv") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/songs/0/artists/0/name"), ""), "Boards of Canada") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/songs/0/artists/0/id"), ""), "UC_boc_123") == 0);
    uint64_t dur = 0;
    assert(sb_json_as_u64(sb_json_ptr(p, "/songs/0/duration"), &dur) && dur == 151);

    assert(strcmp(sb_json_str(sb_json_ptr(p, "/songs/1/videoId"), ""), "A2zKARkpDW4") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/songs/1/title"), ""), "Dayvan Cowboy") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/songs/1/album/name"), ""), "The Campfire Headphase") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/songs/1/album/id"), ""), "MPREb_campfire") == 0);
    assert(sb_json_as_u64(sb_json_ptr(p, "/songs/1/duration"), &dur) && dur == 300);

    const sb_json_t *albums = sb_json_ptr(p, "/albums");
    assert(albums && albums->type == SB_JSON_ARR && albums->u.arr.len == 1);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/albums/0/browseId"), ""), "MPREb_mhtrtc") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/albums/0/title"), ""), "Music Has the Right to Children") == 0);

    const sb_json_t *all = sb_json_ptr(p, "/all");
    assert(all && all->type == SB_JSON_ARR && all->u.arr.len == 3);

    sb_buf_free(&out);
    sb_arena_free(&a1);
    sb_arena_free(&a2);
}

static void test_golden_album(void) {
    sb_arena_t a1, a2;
    sb_arena_init(&a1, 16384);
    sb_arena_init(&a2, 16384);
    sb_json_t *fix = load_fixture(&a1, "album");

    sb_buf_t out;
    sb_buf_init(&out);
    assert(sb_parse_browse("MPREb_geogaddi", fix, &out));

    sb_json_t *p = sb_json_parse(&a2, out.data, out.len, NULL, 0);
    assert(p != NULL);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/kind"), ""), "album") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/title"), ""), "Geogaddi") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/subtitle"), ""), "Album \xC2\xB7 2002") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/playlistId"), ""), "OLAK5uy_geogaddi") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/artists/0/name"), ""), "Boards of Canada") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/artists/0/id"), ""), "UC_boc_123") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/thumb"), ""),
                  "https://lh3.googleusercontent.com/geogaddi=w544-h544-l90-rj") == 0);

    const sb_json_t *tracks = sb_json_ptr(p, "/tracks");
    assert(tracks && tracks->type == SB_JSON_ARR && tracks->u.arr.len == 1);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/tracks/0/videoId"), ""), "F7bKe_Zgk4o") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/tracks/0/title"), ""), "Music Is Math") == 0);
    uint64_t dur = 0;
    assert(sb_json_as_u64(sb_json_ptr(p, "/tracks/0/duration"), &dur) && dur == 321);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/tracks/0/artists/0/name"), ""), "Boards of Canada") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/tracks/0/album/name"), ""), "Geogaddi") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/tracks/0/thumb"), ""),
                  "https://lh3.googleusercontent.com/geogaddi=w120-h120-l90-rj") == 0);

    sb_buf_free(&out);
    sb_arena_free(&a1);
    sb_arena_free(&a2);
}

static void test_golden_playlist(void) {
    sb_arena_t a1, a2;
    sb_arena_init(&a1, 16384);
    sb_arena_init(&a2, 16384);
    sb_json_t *fix = load_fixture(&a1, "playlist");

    sb_buf_t out;
    sb_buf_init(&out);
    assert(sb_parse_browse("VLPL_late_night", fix, &out));

    sb_json_t *p = sb_json_parse(&a2, out.data, out.len, NULL, 0);
    assert(p != NULL);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/kind"), ""), "playlist") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/title"), ""), "Late Night Coding") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/subtitle"), ""), "2 songs \xC2\xB7 8 minutes") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/author"), ""), "ogremagi") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/playlistId"), ""), "PL_late_night") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/continuation"), ""), "CONT_PL_2") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/tracks/0/videoId"), ""), "UBS4Gi1y_nc") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/tracks/0/title"), ""), "Windowlicker") == 0);
    uint64_t dur = 0;
    assert(sb_json_as_u64(sb_json_ptr(p, "/tracks/0/duration"), &dur) && dur == 367);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/tracks/0/playlistId"), ""), "PL_late_night") == 0);

    sb_buf_free(&out);
    sb_arena_free(&a1);
    sb_arena_free(&a2);
}

static void test_golden_artist(void) {
    sb_arena_t a1, a2;
    sb_arena_init(&a1, 16384);
    sb_arena_init(&a2, 16384);
    sb_json_t *fix = load_fixture(&a1, "artist");

    sb_buf_t out;
    sb_buf_init(&out);
    assert(sb_parse_browse("UC_aphex", fix, &out));

    sb_json_t *p = sb_json_parse(&a2, out.data, out.len, NULL, 0);
    assert(p != NULL);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/kind"), ""), "artist") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/title"), ""), "Aphex Twin") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/subtitle"), ""), "3.4M monthly audience") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/shuffle/videoId"), ""), "UBS4Gi1y_nc") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/shuffle/playlistId"), ""), "RDEM_aphex_shuffle") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/shuffle/params"), ""), "wAEB8gECGAE=") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/radio/playlistId"), ""), "RDAMPL_aphex_radio") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/sections/0/title"), ""), "Top songs") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/sections/0/items/0/videoId"), ""), "MBFXJw7n-fU") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/sections/0/items/0/title"), ""), "Avril 14th") == 0);

    sb_buf_free(&out);
    sb_arena_free(&a1);
    sb_arena_free(&a2);
}

static void test_golden_watch(void) {
    sb_arena_t a;
    sb_arena_init(&a, 16384);
    sb_json_t *fix = load_fixture(&a, "watch");

    sb_watch_info_t w;
    sb_parse_watch_info(fix, &w);
    assert(strcmp(w.lyrics_id, "MPLYt_roygbiv_lyrics") == 0);
    assert(strcmp(w.like_status, "LIKE") == 0);
    assert(strcmp(w.continuation, "CONT_WATCH_2") == 0);
    assert(w.queue.len == 2);

    const sb_track_t *t0 = &w.queue.items[0];
    assert(strcmp(t0->video_id, "yT0gRc2c2wQ") == 0);
    assert(strcmp(t0->title, "Roygbiv") == 0);
    assert(t0->artist_count == 1 && strcmp(t0->artists[0].name, "Boards of Canada") == 0);
    assert(t0->has_album && strcmp(t0->album.name, "Music Has the Right to Children") == 0);
    assert(fabs(t0->duration - 151.0) < 1e-6);
    assert(t0->like_status && strcmp(t0->like_status, "LIKE") == 0);

    const sb_track_t *t1 = &w.queue.items[1];
    assert(strcmp(t1->video_id, "A2zKARkpDW4") == 0);
    assert(strcmp(t1->title, "Dayvan Cowboy") == 0);
    assert(fabs(t1->duration - 300.0) < 1e-6);

    sb_watch_info_free(&w);
    sb_arena_free(&a);
}

static void test_golden_lyrics(void) {
    sb_arena_t a1, a2;
    sb_arena_init(&a1, 8192);
    sb_arena_init(&a2, 8192);
    sb_json_t *ft = load_fixture(&a1, "lyrics_timed");
    sb_json_t *fp = load_fixture(&a1, "lyrics_plain");

    sb_buf_t out;
    sb_buf_init(&out);
    assert(sb_parse_lyrics(ft, NULL, &out));
    sb_json_t *p = sb_json_parse(&a2, out.data, out.len, NULL, 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/kind"), ""), "timed") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/source"), ""), "Source: Musixmatch") == 0);
    uint64_t t0 = 0, e0 = 0;
    assert(sb_json_as_u64(sb_json_ptr(p, "/lines/0/t"), &t0) && t0 == 1000);
    assert(sb_json_as_u64(sb_json_ptr(p, "/lines/0/end"), &e0) && e0 == 5000);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/lines/0/text"), ""), "First line") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/lines/1/text"), ""), "Second line") == 0);

    sb_arena_reset(&a2);
    assert(sb_parse_lyrics(NULL, fp, &out));
    p = sb_json_parse(&a2, out.data, out.len, NULL, 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/kind"), ""), "plain") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/text"), ""), "Line one\nLine two") == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/source"), ""), "Source: LyricFind") == 0);

    sb_arena_reset(&a2);
    assert(sb_parse_lyrics(NULL, NULL, &out));
    p = sb_json_parse(&a2, out.data, out.len, NULL, 0);
    assert(strcmp(sb_json_str(sb_json_ptr(p, "/kind"), ""), "none") == 0);

    sb_buf_free(&out);
    sb_arena_free(&a1);
    sb_arena_free(&a2);
}

static void test_ejs_and_bytecode_cache(void) {
    char js_url[256], hash[64];
    uint64_t sts = 0;
    assert(sb_ejs_extract_js_url(
        "{\"PLAYER_JS_URL\":\"\\/s\\/player\\/abcd1234\\/player_ias.vflset\\/en_US\\/base.js\"}",
        js_url, sizeof(js_url)));
    assert(strcmp(js_url, "/s/player/abcd1234/player_ias.vflset/en_US/base.js") == 0);
    sb_ejs_extract_player_hash(js_url, hash, sizeof(hash));
    assert(strcmp(hash, "abcd1234") == 0);
    assert(sb_ejs_extract_sts("foo,signatureTimestamp:20789,bar", &sts) && sts == 20789);

    char tmp_dir[128];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/sb_p3_ejs_%d", (int)getpid());
    (void)sb_remove_tree(tmp_dir);
    assert(sb_mkdir_p(tmp_dir, 0755));

    char pre_path[256];
    snprintf(pre_path, sizeof(pre_path), "%s/mock.pre.js", tmp_dir);
    const char *mock_pre =
        "_result.n = (val) => 'solved_n_' + val;\n"
        "_result.sig = (val) => val.split('').reverse().join('');\n";
    assert(sb_write_atomic(pre_path, mock_pre, strlen(mock_pre), 0644));

    sb_player_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    snprintf(meta.js_hash, sizeof(meta.js_hash), "mock");
    meta.sts = 20000;
    snprintf(meta.preprocessed_path, sizeof(meta.preprocessed_path), "%s", pre_path);

    /* Boot #1: compiles yt-dlp/ejs bundles & writes disk bytecode cache */
    sb_ejs_t *ejs1 = sb_ejs_new(tmp_dir);
    assert(ejs1 != NULL);
    char *on = NULL, *os = NULL;
    sb_err_t err;
    assert(sb_ejs_solve(ejs1, &meta, "abc123", "xyz", &on, &os, &err));
    assert(on && strcmp(on, "solved_n_abc123") == 0);
    assert(os && strcmp(os, "zyx") == 0);
    free(on); free(os);

    /* Second solve reuses in-memory preprocessed player */
    assert(sb_ejs_solve(ejs1, &meta, "second", NULL, &on, &os, &err));
    assert(on && strcmp(on, "solved_n_second") == 0);
    assert(os == NULL);
    free(on);
    sb_ejs_free(ejs1);

    /* Boot #2: reloads from disk solver-*.qbc bytecode cache */
    sb_ejs_t *ejs2 = sb_ejs_new(tmp_dir);
    assert(sb_ejs_solve(ejs2, &meta, "cached", NULL, &on, &os, &err));
    assert(on && strcmp(on, "solved_n_cached") == 0);
    free(on);
    sb_ejs_free(ejs2);

    (void)sb_remove_tree(tmp_dir);
}

static void test_stream_helpers(void) {
    sb_arena_t a;
    sb_arena_init(&a, 8192);
    const char *fmts_src = "["
        "{\"itag\":140,\"bitrate\":130000,\"mimeType\":\"audio/mp4; codecs=\\\"mp4a.40.2\\\"\",\"url\":\"https://example.com/aac\"},"
        "{\"itag\":251,\"bitrate\":135000,\"mimeType\":\"audio/webm; codecs=\\\"opus\\\"\",\"url\":\"https://example.com/opus\"},"
        "{\"itag\":774,\"bitrate\":395000,\"mimeType\":\"audio/webm; codecs=\\\"opus\\\"\",\"signatureCipher\":\"s=abc&sp=sig&url=https%3A%2F%2Fexample.com%2Fprem\"}"
        "]";
    sb_json_t *fmts = sb_json_parse(&a, fmts_src, strlen(fmts_src), NULL, 0);
    assert(fmts != NULL);

    uint64_t itag = 0;
    const sb_json_t *b1 = sb_stream_pick_best_format(fmts, true);
    assert(b1 && sb_json_as_u64(sb_json_obj_get(b1, "itag"), &itag) && itag == 251);
    const sb_json_t *b2 = sb_stream_pick_best_format(fmts, false);
    assert(b2 && sb_json_as_u64(sb_json_obj_get(b2, "itag"), &itag) && itag == 774);

    /* Loudness extraction precedence */
    const char *pl_src = "{\"playerConfig\":{\"audioConfig\":{\"loudnessDb\":2.5,\"trackAbsoluteLoudnessLkfs\":-11.5,\"loudnessTargetLkfs\":-14.0}}}";
    sb_json_t *pl = sb_json_parse(&a, pl_src, strlen(pl_src), NULL, 0);
    const char *f_loud_src = "{\"itag\":251,\"loudnessDb\":2.1}";
    sb_json_t *f_loud = sb_json_parse(&a, f_loud_src, strlen(f_loud_src), NULL, 0);
    double db = 0.0;
    assert(sb_stream_extract_loudness_db(pl, f_loud, &db) && fabs(db - 2.1) < 1e-6);
    assert(sb_stream_extract_loudness_db(pl, b1, &db) && fabs(db - 2.5) < 1e-6);

    /* Query param get & set */
    sb_buf_t qp;
    sb_buf_init(&qp);
    assert(sb_url_query_param("https://ex.com/v?a=1&n=orig_n&b=2", "n", &qp));
    assert(strcmp(qp.data, "orig_n") == 0);
    assert(sb_url_set_query_param("https://ex.com/v?a=1&n=orig_n&b=2", "n", "new+n", true, &qp));
    assert(strcmp(qp.data, "https://ex.com/v?a=1&n=new%2Bn&b=2") == 0);
    sb_buf_free(&qp);
    sb_arena_free(&a);
}

int main(void) {
    test_golden_search();
    test_golden_album();
    test_golden_playlist();
    test_golden_artist();
    test_golden_watch();
    test_golden_lyrics();
    test_ejs_and_bytecode_cache();
    test_stream_helpers();
    printf("test_phase3: ALL PASSED (7/7 golden fixtures + QuickJS EJS + bytecode cache)\n");
    return 0;
}
