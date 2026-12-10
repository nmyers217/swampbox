#include "app/cli.h"
#include "app/engine.h"
#include "app/server.h"
#include "core/buf.h"
#include "core/config.h"
#include "core/json.h"
#include "core/log.h"
#include "core/loop.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* ---------- Minimal valid WebM/Opus payload builder (reused from Phase 4) ---------- */

static void ebml_vint_id(sb_buf_t *b, uint32_t id) {
    uint8_t tmp[4];
    size_t n = 0;
    if (id > 0xFFFFFFU) { tmp[0] = (uint8_t)(id >> 24); tmp[1] = (uint8_t)(id >> 16); tmp[2] = (uint8_t)(id >> 8); tmp[3] = (uint8_t)id; n = 4; }
    else if (id > 0xFFFFU) { tmp[0] = (uint8_t)(id >> 16); tmp[1] = (uint8_t)(id >> 8); tmp[2] = (uint8_t)id; n = 3; }
    else if (id > 0xFFU) { tmp[0] = (uint8_t)(id >> 8); tmp[1] = (uint8_t)id; n = 2; }
    else { tmp[0] = (uint8_t)id; n = 1; }
    assert(sb_buf_append(b, tmp, n));
}

static void ebml_vint_size(sb_buf_t *b, size_t sz) {
    if (sz < 0x7EU) {
        uint8_t v = (uint8_t)(0x80U | sz);
        assert(sb_buf_append(b, &v, 1));
    } else if (sz < 0x3FFEU) {
        uint8_t v[2] = { (uint8_t)(0x40U | (sz >> 8)), (uint8_t)(sz & 0xFFU) };
        assert(sb_buf_append(b, v, 2));
    } else {
        uint8_t v[4] = {
            (uint8_t)(0x10U | ((sz >> 24) & 0x0FU)),
            (uint8_t)((sz >> 16) & 0xFFU),
            (uint8_t)((sz >> 8) & 0xFFU),
            (uint8_t)(sz & 0xFFU)
        };
        assert(sb_buf_append(b, v, 4));
    }
}

static void ebml_elem(sb_buf_t *b, uint32_t id, const void *data, size_t len) {
    ebml_vint_id(b, id);
    ebml_vint_size(b, len);
    if (len > 0) assert(sb_buf_append(b, data, len));
}

static void ebml_uint(sb_buf_t *b, uint32_t id, uint64_t val) {
    uint8_t buf[8];
    size_t n = 0;
    do {
        buf[7 - n] = (uint8_t)(val & 0xFFU);
        val >>= 8;
        n++;
    } while (val > 0);
    ebml_elem(b, id, buf + (8 - n), n);
}

static void build_tiny_webm(sb_buf_t *out) {
    sb_buf_init(out);

    sb_buf_t hdr; sb_buf_init(&hdr);
    ebml_elem(&hdr, 0x4282, "webm", 4);
    ebml_elem(out, 0x1A45DFA3U, hdr.data, hdr.len);
    sb_buf_free(&hdr);

    sb_buf_t seg; sb_buf_init(&seg);
    sb_buf_t info; sb_buf_init(&info);
    ebml_uint(&info, 0x2AD7B1U, 1000000ULL);
    uint64_t dur_bits = 0;
    double dur_ms = 2000.0;
    memcpy(&dur_bits, &dur_ms, 8);
    uint8_t dur_be[8];
    for (int i = 0; i < 8; i++) dur_be[i] = (uint8_t)((dur_bits >> ((7 - i) * 8)) & 0xFFU);
    ebml_elem(&info, 0x4489U, dur_be, 8);
    ebml_elem(&seg, 0x1549A966U, info.data, info.len);
    sb_buf_free(&info);

    sb_buf_t audio; sb_buf_init(&audio);
    uint32_t sr_bits = 0;
    float sr_f = 48000.0f;
    memcpy(&sr_bits, &sr_f, 4);
    uint8_t sr_be[4] = { (uint8_t)(sr_bits >> 24), (uint8_t)(sr_bits >> 16), (uint8_t)(sr_bits >> 8), (uint8_t)sr_bits };
    ebml_elem(&audio, 0xB5U, sr_be, 4);
    ebml_uint(&audio, 0x9FU, 2);

    sb_buf_t te; sb_buf_init(&te);
    ebml_uint(&te, 0xD7U, 1);
    ebml_uint(&te, 0x83U, 2);
    ebml_elem(&te, 0x86U, "A_OPUS", 6);
    ebml_elem(&te, 0xE1U, audio.data, audio.len);
    sb_buf_free(&audio);

    sb_buf_t tracks; sb_buf_init(&tracks);
    ebml_elem(&tracks, 0xAEU, te.data, te.len);
    sb_buf_free(&te);
    ebml_elem(&seg, 0x1654AE6BU, tracks.data, tracks.len);
    sb_buf_free(&tracks);

    /* Cluster with 5 tiny silent Opus packets (TOC 0xFC + 2 bytes). */
    sb_buf_t cl; sb_buf_init(&cl);
    ebml_uint(&cl, 0xE7U, 0);
    for (int i = 0; i < 5; i++) {
        uint8_t blk[7] = { 0x81, 0x00, (uint8_t)(i * 20), 0x80, 0xFC, 0xFF, 0xFE };
        ebml_elem(&cl, 0xA3U, blk, sizeof(blk));
    }
    ebml_elem(&seg, 0x1F43B675U, cl.data, cl.len);
    sb_buf_free(&cl);

    ebml_elem(out, 0x18538067U, seg.data, seg.len);
    sb_buf_free(&seg);
}

/* ---------- Loopback Mock InnerTube + Media HTTP Server ---------- */

typedef struct {
    int listen_fd;
    uint16_t port;
    atomic_bool stop;
    sb_buf_t webm;
    char *search_fixture;
    char *album_fixture;
    char *lyrics_timed_fixture;
    char *lyrics_plain_fixture;
} mock_http_t;

static char *load_fixture_str(const char *rel) {
    char path[512];
    snprintf(path, sizeof(path), "../crates/swampbox-daemon/tests/fixtures/%s", rel);
    size_t len = 0;
    char *raw = sb_read_file(path, 8U * 1024U * 1024U, &len);
    assert(raw != NULL && len > 0);
    return raw;
}

static void http_send(int fd, int status, const char *ctype, const void *body, size_t len,
                      const char *extra_hdrs) {
    char hdr[512];
    int hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %zu\r\n"
                      "%s"
                      "Connection: close\r\n\r\n",
                      status, status == 206 ? "Partial Content" : status == 200 ? "OK" : "Not Found",
                      ctype, len, extra_hdrs ? extra_hdrs : "");
    (void)write(fd, hdr, (size_t)hn);
    if (body && len > 0) {
        size_t off = 0;
        const uint8_t *p = body;
        while (off < len) {
            ssize_t w = write(fd, p + off, len - off);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
}

static void handle_mock_client(mock_http_t *m, int cfd) {
    sb_buf_t req;
    sb_buf_init(&req);
    char tmp[4096];
    size_t hdr_end = 0;
    size_t content_len = 0;

    for (;;) {
        ssize_t n = read(cfd, tmp, sizeof(tmp));
        if (n <= 0) break;
        assert(sb_buf_append(&req, tmp, (size_t)n));
        if (!hdr_end) {
            char *p = strstr(req.data, "\r\n\r\n");
            if (p) {
                hdr_end = (size_t)(p - req.data) + 4;
                const char *cl = strcasestr(req.data, "Content-Length:");
                if (cl && cl < p) content_len = (size_t)strtoull(cl + 15, NULL, 10);
            }
        }
        if (hdr_end && req.len >= hdr_end + content_len) break;
    }

    if (!req.data || hdr_end == 0) {
        sb_buf_free(&req);
        close(cfd);
        return;
    }

    const char *body = req.data + hdr_end;

    /* Route requests */
    if (strstr(req.data, "GET /media/")) {
        size_t start = 0;
        size_t end = m->webm.len > 0 ? m->webm.len - 1 : 0;
        bool is_range = false;
        const char *rh = strcasestr(req.data, "Range: bytes=");
        if (rh && rh < req.data + hdr_end) {
            unsigned long s = 0, e = 0;
            if (sscanf(rh + 13, "%lu-%lu", &s, &e) == 2) {
                start = s; end = e; is_range = true;
            } else if (sscanf(rh + 13, "%lu-", &s) == 1) {
                start = s; is_range = true;
            }
            if (end >= m->webm.len) end = m->webm.len - 1;
        }
        if (is_range && start <= end && start < m->webm.len) {
            char cr[128];
            snprintf(cr, sizeof(cr), "Accept-Ranges: bytes\r\nContent-Range: bytes %zu-%zu/%zu\r\n",
                     start, end, m->webm.len);
            http_send(cfd, 206, "audio/webm", m->webm.data + start, end - start + 1, cr);
        } else {
            http_send(cfd, 200, "audio/webm", m->webm.data, m->webm.len, "Accept-Ranges: bytes\r\n");
        }
    } else if (strstr(req.data, "/youtubei/v1/search")) {
        http_send(cfd, 200, "application/json", m->search_fixture, strlen(m->search_fixture), NULL);
    } else if (strstr(req.data, "/youtubei/v1/music/get_search_suggestions")) {
        const char *js = "{\"contents\":[{\"searchSuggestionsSectionRenderer\":{\"contents\":["
                         "{\"searchSuggestionRenderer\":{\"navigationEndpoint\":{\"searchEndpoint\":{\"query\":\"daft punk\"}}}},"
                         "{\"searchSuggestionRenderer\":{\"navigationEndpoint\":{\"searchEndpoint\":{\"query\":\"daft punk discovery\"}}}}"
                         "]}}]}";
        http_send(cfd, 200, "application/json", js, strlen(js), NULL);
    } else if (strstr(req.data, "/youtubei/v1/browse/edit_playlist")) {
        const char *js = "{\"status\":\"STATUS_SUCCEEDED\"}";
        http_send(cfd, 200, "application/json", js, strlen(js), NULL);
    } else if (strstr(req.data, "/youtubei/v1/browse")) {
        if (strstr(body, "MPLYt_timed")) {
            if (strstr(body, "ANDROID_MUSIC")) {
                http_send(cfd, 200, "application/json", m->lyrics_timed_fixture, strlen(m->lyrics_timed_fixture), NULL);
            } else {
                http_send(cfd, 200, "application/json", m->lyrics_plain_fixture, strlen(m->lyrics_plain_fixture), NULL);
            }
        } else if (strstr(body, "VLLM")) {
            const char *js = "{\"contents\":{\"singleColumnBrowseResultsRenderer\":{\"tabs\":[{\"tabRenderer\":{\"content\":{\"sectionListRenderer\":{\"contents\":[{\"musicPlaylistShelfRenderer\":{\"contents\":["
                             "{\"musicResponsiveListItemRenderer\":{\"playlistItemData\":{\"videoId\":\"dQw4w9WgXcQ\"},\"flexColumns\":[{\"musicResponsiveListItemFlexColumnRenderer\":{\"text\":{\"runs\":[{\"text\":\"Mock Liked 1\"}]}}},{\"musicResponsiveListItemFlexColumnRenderer\":{\"text\":{\"runs\":[{\"text\":\"Mock Artist\"}]}}}]}}"
                             "]}}]}}}}]}}}";
            http_send(cfd, 200, "application/json", js, strlen(js), NULL);
        } else {
            http_send(cfd, 200, "application/json", m->album_fixture, strlen(m->album_fixture), NULL);
        }
    } else if (strstr(req.data, "/youtubei/v1/next")) {
        if (strstr(body, "CONT_PAGE_2")) {
            const char *js = "{\"continuationContents\":{\"playlistPanelContinuation\":{\"contents\":["
                             "{\"playlistPanelVideoRenderer\":{\"videoId\":\"zzz99988877\",\"title\":{\"runs\":[{\"text\":\"Extra Track\"}]},\"longBylineText\":{\"runs\":[{\"text\":\"Extra Artist\"}]},\"lengthText\":{\"runs\":[{\"text\":\"3:00\"}]}}}"
                             "]}}}";
            http_send(cfd, 200, "application/json", js, strlen(js), NULL);
        } else {
            const char *js = "{\"contents\":{\"singleColumnMusicWatchNextResultsRenderer\":{\"tabbedRenderer\":{\"watchNextTabbedResultsRenderer\":{\"tabs\":["
                             "{\"tabRenderer\":{\"content\":{\"musicQueueRenderer\":{\"content\":{\"playlistPanelRenderer\":{\"contents\":["
                             "{\"playlistPanelVideoRenderer\":{\"videoId\":\"dQw4w9WgXcQ\",\"title\":{\"runs\":[{\"text\":\"Track One\"}]},\"longBylineText\":{\"runs\":[{\"text\":\"Artist One\"}]},\"lengthText\":{\"runs\":[{\"text\":\"0:02\"}]}}},"
                             "{\"playlistPanelVideoRenderer\":{\"videoId\":\"abc12345678\",\"title\":{\"runs\":[{\"text\":\"Track Two\"}]},\"longBylineText\":{\"runs\":[{\"text\":\"Artist Two\"}]},\"lengthText\":{\"runs\":[{\"text\":\"0:02\"}]}}}"
                             "],\"continuations\":[{\"nextContinuationData\":{\"continuation\":\"CONT_PAGE_2\"}}]}}}}}},"
                             "{\"tabRenderer\":{\"endpoint\":{\"browseEndpoint\":{\"browseId\":\"MPLYt_timed\"}}}}"
                             "]}}}}}";
            http_send(cfd, 200, "application/json", js, strlen(js), NULL);
        }
    } else if (strstr(req.data, "/youtubei/v1/music/get_queue")) {
        const char *js = "{\"queueDatas\":[{\"content\":{\"playlistPanelVideoRenderer\":{\"videoId\":\"qadd1234567\",\"title\":{\"runs\":[{\"text\":\"Queued Track\"}]},\"longBylineText\":{\"runs\":[{\"text\":\"Queued Artist\"}]},\"lengthText\":{\"runs\":[{\"text\":\"2:30\"}]}}}}]}";
        http_send(cfd, 200, "application/json", js, strlen(js), NULL);
    } else if (strstr(req.data, "/youtubei/v1/player")) {
        char js[1024];
        snprintf(js, sizeof(js),
                 "{\"playabilityStatus\":{\"status\":\"OK\"},"
                 "\"videoDetails\":{\"title\":\"Stream Title\",\"author\":\"Stream Author\",\"lengthSeconds\":\"2\"},"
                 "\"playerConfig\":{\"audioConfig\":{\"loudnessDb\":-1.5}},"
                 "\"streamingData\":{\"adaptiveFormats\":[{"
                 "\"itag\":251,\"url\":\"http://127.0.0.1:%u/media/track.webm\","
                 "\"mimeType\":\"audio/webm; codecs=\\\"opus\\\"\",\"bitrate\":128000,\"approxDurationMs\":\"2000\""
                 "}]}}",
                 (unsigned)m->port);
        http_send(cfd, 200, "application/json", js, strlen(js), NULL);
    } else if (strstr(req.data, "/youtubei/v1/account/account_menu")) {
        const char *js = "{\"actions\":[{\"openPopupAction\":{\"popup\":{\"multiPageMenuRenderer\":{\"header\":{\"activeAccountHeaderRenderer\":{\"accountName\":{\"runs\":[{\"text\":\"Swamp Tester\"}]},\"email\":{\"runs\":[{\"text\":\"tester@example.com\"}]},\"accountPhoto\":{\"thumbnails\":[{\"url\":\"https://lh3.googleusercontent.com/avatar.jpg\"}]}}}}}}}]}";
        http_send(cfd, 200, "application/json", js, strlen(js), NULL);
    } else if (strstr(req.data, "/getAccountSwitcherEndpoint")) {
        const char *js = ")]}'\n{\"data\":{\"actions\":[{\"getMultiPageMenuAction\":{\"menu\":{\"multiPageMenuRenderer\":{\"sections\":[{\"accountSectionListRenderer\":{\"contents\":[{\"accountItemSectionRenderer\":{\"contents\":["
                         "{\"accountItem\":{\"accountName\":{\"simpleText\":\"Primary\"},\"channelHandle\":{\"simpleText\":\"@primary\"},\"isSelected\":true,\"serviceEndpoint\":{\"selectActiveIdentityEndpoint\":{\"supportedTokens\":[{\"accountSigninToken\":{\"signinUrl\":\"\"}}]}}}},"
                         "{\"accountItem\":{\"accountName\":{\"simpleText\":\"Brand\"},\"channelHandle\":{\"simpleText\":\"@brand\"},\"isSelected\":false,\"serviceEndpoint\":{\"selectActiveIdentityEndpoint\":{\"supportedTokens\":[{\"datasyncIdToken\":{\"datasyncIdToken\":\"10987654321||\"}}]}}}}"
                         "]}}]}}]}}}}]}}";
        http_send(cfd, 200, "application/json", js, strlen(js), NULL);
    } else if (strstr(req.data, "/youtubei/v1/like/")) {
        http_send(cfd, 200, "application/json", "{}", 2, NULL);
    } else if (strstr(req.data, "/youtubei/v1/playlist/create")) {
        const char *js = "{\"playlistId\":\"PL_NEW_123\"}";
        http_send(cfd, 200, "application/json", js, strlen(js), NULL);
    } else if (strstr(req.data, "/youtubei/v1/playlist/get_add_to_playlist")) {
        const char *js = "{\"contents\":[{\"addToPlaylistRenderer\":{\"playlists\":[{\"playlistAddToOptionRenderer\":{\"playlistId\":\"PL_EXIST_1\",\"title\":{\"simpleText\":\"My Mix\"}}}]}}]}";
        http_send(cfd, 200, "application/json", js, strlen(js), NULL);
    } else {
        http_send(cfd, 404, "application/json", "{\"error\":\"not found\"}", 21, NULL);
    }

    sb_buf_free(&req);
    close(cfd);
}

static void *mock_http_thread(void *arg) {
    mock_http_t *m = arg;
    while (!atomic_load_explicit(&m->stop, memory_order_acquire)) {
        int cfd = accept(m->listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        handle_mock_client(m, cfd);
    }
    return NULL;
}

static void *run_loop_fn(void *arg) {
    (void)sb_loop_run((sb_loop_t *)arg);
    return NULL;
}

static void seed_session(const char *data_dir) {
    char path[SB_PATH_MAX];
    snprintf(path, sizeof(path), "%.1000s/session.json", data_dir);
    const char *sess =
        "{\"cookies\":["
        "{\"name\":\"SAPISID\",\"value\":\"mock_sapisid_value\",\"domain\":\".youtube.com\"},"
        "{\"name\":\"SID\",\"value\":\"mock_sid_value\",\"domain\":\".youtube.com\"}"
        "],\"page_id\":null,\"auth_user\":\"0\",\"visitor_data\":\"CgtNb2NrVmlzaXRvcg==\"}";
    assert(sb_write_atomic(path, sess, strlen(sess), 0600));
}

int main(void) {
    sb_log_set_level(SB_LOG_WARN);

    /* 1. Start mock InnerTube + media server */
    mock_http_t mock;
    memset(&mock, 0, sizeof(mock));
    atomic_init(&mock.stop, false);
    build_tiny_webm(&mock.webm);
    mock.search_fixture = load_fixture_str("search.json");
    mock.album_fixture = load_fixture_str("album.json");
    mock.lyrics_timed_fixture = load_fixture_str("lyrics_timed.json");
    mock.lyrics_plain_fixture = load_fixture_str("lyrics_plain.json");

    mock.listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(mock.listen_fd >= 0);
    int yes = 1;
    setsockopt(mock.listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(mock.listen_fd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
    socklen_t slen = sizeof(sin);
    assert(getsockname(mock.listen_fd, (struct sockaddr *)&sin, &slen) == 0);
    mock.port = ntohs(sin.sin_port);
    assert(listen(mock.listen_fd, 16) == 0);

    pthread_t mock_th;
    assert(pthread_create(&mock_th, NULL, mock_http_thread, &mock) == 0);

    /* 2. Boot full real C11 daemon on temp dirs */
    char root[256];
    snprintf(root, sizeof(root), "/tmp/sb-c11-p6-e2e-%d", (int)getpid());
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
    assert(sb_paths_ensure_dirs(&paths));
    seed_session(paths.data_dir);

    sb_tuning_t tuning;
    sb_tuning_from_env(&tuning);
    sb_loop_t *loop = sb_loop_new(false);
    assert(loop != NULL);

    sb_err_t err;
    sb_engine_t *eng = sb_engine_new(loop, &paths, &tuning, &err);
    assert(eng != NULL);
    char origin[128];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%u", (unsigned)mock.port);
    sb_engine_set_innertube_origin(eng, origin);
    sb_engine_set_mpris_enabled(eng, false);

    sb_server_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.on_rpc_async = sb_engine_on_rpc;
    opts.on_viz_change = sb_engine_on_viz_change;
    opts.ud = eng;
    sb_server_t *srv = sb_server_start(loop, &paths, &opts, &err);
    assert(srv != NULL);
    sb_engine_attach_server(eng, srv);

    pthread_t loop_th;
    assert(pthread_create(&loop_th, NULL, run_loop_fn, loop) == 0);

    char cerr[256];

    /* 3. Exercise full RPC surface end-to-end */
    char *r = sb_cli_rpc_raw(&paths, "engine.start", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"status\":\"ready\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "hello", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"signedIn\":true") && strstr(r, "\"Swamp Tester\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "account.list", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"Primary\"") && strstr(r, "\"Brand\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "account.info", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"Swamp Tester\"") && strstr(r, "http://127.0.0.1:"));
    free(r);

    /* Search + art proxy URL rewriting */
    r = sb_cli_rpc_raw(&paths, "search", "{\"q\":\"daft punk\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"ok\":true") && strstr(r, "\"songs\"") && strstr(r, "/art?u="));
    free(r);

    r = sb_cli_rpc_raw(&paths, "suggest", "{\"q\":\"daft\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"daft punk\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "home", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"ok\":true"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "browse", "{\"id\":\"MPREb_test\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"ok\":true") && strstr(r, "\"tracks\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "library", "{\"section\":\"songs\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"Mock Liked 1\""));
    free(r);

    /* Lyrics: ANDROID_MUSIC timed lyrics path */
    r = sb_cli_rpc_raw(&paths, "lyrics", "{\"videoId\":\"dQw4w9WgXcQ\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"kind\":\"timed\"") && strstr(r, "\"lines\""));
    free(r);

    /* Play + queue operations + like + playlists */
    r = sb_cli_rpc_raw(&paths, "play", "{\"videoId\":\"dQw4w9WgXcQ\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"videoId\":\"dQw4w9WgXcQ\"") && strstr(r, "\"audioItag\":\"251\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "queue", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"dQw4w9WgXcQ\"") && strstr(r, "\"abc12345678\"") && strstr(r, "\"more\":true"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "queue.add", "{\"videoId\":\"qadd1234567\",\"mode\":\"next\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"added\":1"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "queue.more", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"added\":1"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "queue.move", "{\"from\":2,\"to\":1}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"moved\":true"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "queue.remove", "{\"index\":3}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"removed\":true"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "shuffle", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"shuffled\":true"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "transport", "{\"action\":\"pause\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"ok\":true"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "seek", "{\"seconds\":1.0}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"seconds\":1"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "like", "{\"videoId\":\"dQw4w9WgXcQ\",\"status\":\"LIKE\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"like\":\"LIKE\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "playlist.create", "{\"title\":\"C11 Mix\",\"videoIds\":[\"dQw4w9WgXcQ\"]}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"playlistId\":\"PL_NEW_123\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "playlist.options", "{\"videoId\":\"dQw4w9WgXcQ\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"PL_EXIST_1\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "playlist.add", "{\"playlistId\":\"PL_EXIST_1\",\"videoId\":\"dQw4w9WgXcQ\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"added\":true"));
    free(r);

    /* Offline download E2E over loopback HTTP -> local file:// playback */
    r = sb_cli_rpc_raw(&paths, "offline.pin", "{\"videoId\":\"dQw4w9WgXcQ\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"ok\":true"));
    free(r);

    bool cached = false;
    for (int i = 0; i < 60; i++) {
        r = sb_cli_rpc_raw(&paths, "offline.status", "{}", cerr, sizeof(cerr));
        assert(r != NULL);
        if (strstr(r, "\"trackCount\":1") && strstr(r, "\"downloading\":false")) {
            cached = true;
            free(r);
            break;
        }
        free(r);
        usleep(50000);
    }
    assert(cached);

    r = sb_cli_rpc_raw(&paths, "offline.play", "{\"videoId\":\"dQw4w9WgXcQ\"}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"offline\":true") && strstr(r, "\"videoId\":\"dQw4w9WgXcQ\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "offline.clear", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"trackCount\":0"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "cache.clear", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"removed\":"));
    free(r);

    /* Persistence across engine.stop -> engine.start */
    r = sb_cli_rpc_raw(&paths, "engine.stop", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"stopped\":true"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "engine.start", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"status\":\"ready\""));
    free(r);

    r = sb_cli_rpc_raw(&paths, "queue", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"dQw4w9WgXcQ\""));
    free(r);

    /* Signout resets queue and account */
    r = sb_cli_rpc_raw(&paths, "signout", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"signedOut\":true"));
    free(r);

    r = sb_cli_rpc_raw(&paths, "hello", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"signedIn\":false") && strstr(r, "\"queueLength\":0"));
    free(r);

    /* Shutdown */
    r = sb_cli_rpc_raw(&paths, "bridge.quit", "{}", cerr, sizeof(cerr));
    assert(r && strstr(r, "\"quitting\":true"));
    free(r);

    pthread_join(loop_th, NULL);
    sb_engine_stop_sync(eng);
    sb_server_free(srv);
    sb_engine_free(eng);
    sb_loop_free(loop);

    atomic_store_explicit(&mock.stop, true, memory_order_release);
    shutdown(mock.listen_fd, SHUT_RDWR);
    close(mock.listen_fd);
    pthread_join(mock_th, NULL);

    sb_buf_free(&mock.webm);
    free(mock.search_fixture);
    free(mock.album_fixture);
    free(mock.lyrics_timed_fixture);
    free(mock.lyrics_plain_fixture);
    assert(sb_remove_tree(root));

    printf("test_phase6_e2e: ALL PASSED (full mocked-InnerTube + playback + offline + persistence E2E)\n");
    return 0;
}
