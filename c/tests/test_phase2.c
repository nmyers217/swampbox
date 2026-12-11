#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include "core/buf.h"
#include "core/config.h"
#include "core/json.h"
#include "core/sha1.h"
#include "net/art.h"
#include "net/dns.h"
#include "net/http.h"
#include "net/tls.h"
#include "psa/crypto.h"
#include "ytm/auth.h"
#include "ytm/innertube.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* Pre-compressed gzip payload for "hello swampbox gzip world!" (26 bytes) */
static const uint8_t GZIP_HELLO[] = {
    0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x03,
    0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0x28, 0x2e, 0x4f, 0xcc,
    0x2d, 0x48, 0xca, 0xaf, 0x50, 0x48, 0xaf, 0xca, 0x2c, 0x50,
    0x28, 0xcf, 0x2f, 0xca, 0x49, 0x51, 0x04, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x1a, 0x00, 0x00, 0x00
};

static void test_dns_local(void) {
    sb_dns_t *dns = sb_dns_new();
    assert(dns != NULL);

    sb_addr_list_t list;
    char err[128] = { 0 };
    assert(sb_dns_resolve(dns, "127.0.0.1", 8080, 1000, &list, err, sizeof(err)));
    assert(list.count == 1);
    assert(list.addrs[0].ss_family == AF_INET);

    assert(sb_dns_resolve(dns, "localhost", 1234, 1000, &list, err, sizeof(err)));
    assert(list.count >= 1);
    assert(list.addrs[0].ss_family == AF_INET);

    /* Second lookup hits cache with different port */
    assert(sb_dns_resolve(dns, "localhost", 5678, 1000, &list, err, sizeof(err)));
    assert(ntohs(((struct sockaddr_in *)&list.addrs[0])->sin_port) == 5678);

    sb_dns_free(dns);
}

static void test_url_and_gzip(void) {
    sb_url_t u;
    assert(sb_url_parse("https://music.youtube.com/youtubei/v1/search?prettyPrint=false#frag",
                        &u, NULL, 0));
    assert(u.https);
    assert(strcmp(u.host, "music.youtube.com") == 0);
    assert(u.port == 443);
    assert(strcmp(u.path_and_query, "/youtubei/v1/search?prettyPrint=false") == 0);

    assert(sb_url_parse("http://127.0.0.1:9123?a=1", &u, NULL, 0));
    assert(!u.https);
    assert(u.port == 9123);
    assert(strcmp(u.path_and_query, "/?a=1") == 0);

    assert(!sb_url_parse("ftp://example.com/", &u, NULL, 0));
    assert(!sb_url_parse("https://user@example.com/", &u, NULL, 0));

    char host[128];
    assert(sb_url_extract_https_host("https://lh3.googleusercontent.com/abc=w544", host, sizeof(host)));
    assert(strcmp(host, "lh3.googleusercontent.com") == 0);
    assert(!sb_url_extract_https_host("http://lh3.googleusercontent.com/abc", host, sizeof(host)));

    sb_buf_t enc, dec;
    sb_buf_init(&enc);
    sb_buf_init(&dec);
    const char *orig = "https://lh3.googleusercontent.com/a b+c?x=1&y=2";
    assert(sb_url_percent_encode_unreserved(orig, &enc));
    assert(strstr(enc.data, "%3A%2F%2F") != NULL);
    assert(sb_url_percent_decode_utf8(enc.data, &dec));
    assert(strcmp(dec.data, orig) == 0);
    sb_buf_free(&enc);
    sb_buf_free(&dec);

    /* Gzip decompress + max_bytes guard */
    sb_buf_t gz;
    sb_buf_init(&gz);
    bool lim = false;
    assert(sb_gzip_decompress(GZIP_HELLO, sizeof(GZIP_HELLO), 1024, &gz, &lim));
    assert(!lim);
    assert(strcmp(gz.data, "hello swampbox gzip world!") == 0);

    assert(!sb_gzip_decompress(GZIP_HELLO, sizeof(GZIP_HELLO), 10, &gz, &lim));
    assert(lim);
    sb_buf_free(&gz);
}

/* ---------- Mock loopback HTTP server for keep-alive / chunked / gzip / redirect / InnerTube ---------- */

typedef struct {
    int listen_fd;
    uint16_t port;
    volatile int stop;
    int connections_accepted;
} mock_http_t;

static void write_str(int fd, const char *s) {
    size_t len = strlen(s);
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, s + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) break;
        off += (size_t)n;
    }
}

static void *mock_http_thread(void *arg) {
    mock_http_t *m = (mock_http_t *)arg;
    while (!m->stop) {
        int cfd = accept(m->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        m->connections_accepted++;

        char buf[8192];
        for (;;) {
            ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
            if (n <= 0) break;
            buf[n] = '\0';

            if (strncmp(buf, "GET /plain ", 11) == 0) {
                write_str(cfd,
                          "HTTP/1.1 200 OK\r\n"
                          "Content-Type: text/plain\r\n"
                          "Content-Length: 5\r\n"
                          "Connection: keep-alive\r\n\r\n"
                          "hello");
            } else if (strncmp(buf, "GET /chunked ", 13) == 0) {
                write_str(cfd,
                          "HTTP/1.1 200 OK\r\n"
                          "Transfer-Encoding: chunked\r\n"
                          "Connection: keep-alive\r\n\r\n"
                          "5\r\nhello\r\n"
                          "6\r\n world\r\n"
                          "0\r\n\r\n");
            } else if (strncmp(buf, "GET /gzip ", 10) == 0) {
                char hdr[256];
                snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Encoding: gzip\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: keep-alive\r\n\r\n",
                         sizeof(GZIP_HELLO));
                write_str(cfd, hdr);
                (void)send(cfd, GZIP_HELLO, sizeof(GZIP_HELLO), MSG_NOSIGNAL);
            } else if (strncmp(buf, "GET /redir ", 11) == 0) {
                write_str(cfd,
                          "HTTP/1.1 302 Found\r\n"
                          "Location: /plain\r\n"
                          "Content-Length: 0\r\n"
                          "Connection: close\r\n\r\n");
                break;
            } else if (strncmp(buf, "POST /youtubei/v1/search", 24) == 0) {
                const char *body = "{\"responseContext\":{\"visitorData\":\"VIS123\"},\"items\":[\"ok\"]}";
                char hdr[512];
                snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/json\r\n"
                         "Set-Cookie: __Secure-1PSIDTS=rotated_ts; Domain=.youtube.com; Path=/\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: keep-alive\r\n\r\n%s",
                         strlen(body), body);
                write_str(cfd, hdr);
            } else if (strncmp(buf, "GET /getAccountSwitcherEndpoint", 31) == 0) {
                const char *body = ")]}'\n{\"data\":{\"actions\":[{\"ok\":true}]}}";
                char hdr[512];
                snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/json\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: close\r\n\r\n%s",
                         strlen(body), body);
                write_str(cfd, hdr);
                break;
            } else {
                write_str(cfd, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                break;
            }
        }
        close(cfd);
    }
    return NULL;
}

static void test_http_and_innertube(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(lfd >= 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;
    assert(bind(lfd, (struct sockaddr *)&sin, sizeof(sin)) == 0);
    assert(listen(lfd, 8) == 0);
    socklen_t slen = sizeof(sin);
    assert(getsockname(lfd, (struct sockaddr *)&sin, &slen) == 0);

    mock_http_t mock = { .listen_fd = lfd, .port = ntohs(sin.sin_port), .stop = 0, .connections_accepted = 0 };
    pthread_t th;
    assert(pthread_create(&th, NULL, mock_http_thread, &mock) == 0);

    sb_http_t *http = sb_http_new();
    assert(http != NULL);

    char url[128];
    sb_http_resp_t resp;

    /* 1. Plain + keep-alive reuse */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/plain", (unsigned)mock.port);
    sb_http_req_t req = { .method = "GET", .url = url, .timeout_ms = 5000, .accept_gzip = true };
    assert(sb_http_send(http, &req, &resp));
    assert(resp.status == 200);
    assert(strcmp(resp.body.data, "hello") == 0);
    sb_http_resp_free(&resp);

    /* 2. Chunked on same keep-alive connection */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/chunked", (unsigned)mock.port);
    req.url = url;
    assert(sb_http_send(http, &req, &resp));
    assert(resp.status == 200);
    assert(strcmp(resp.body.data, "hello world") == 0);
    sb_http_resp_free(&resp);

    /* 3. Gzip on same keep-alive connection */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/gzip", (unsigned)mock.port);
    req.url = url;
    assert(sb_http_send(http, &req, &resp));
    assert(resp.status == 200);
    assert(strcmp(resp.body.data, "hello swampbox gzip world!") == 0);
    sb_http_resp_free(&resp);

    /* All 3 requests reused 1 keep-alive connection! */
    assert(mock.connections_accepted == 1);

    /* 4. Redirect */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/redir", (unsigned)mock.port);
    req.url = url;
    assert(sb_http_send(http, &req, &resp));
    assert(resp.status == 200);
    assert(strcmp(resp.body.data, "hello") == 0);
    sb_http_resp_free(&resp);

    /* 5. Download to file */
    char dl_path[128];
    snprintf(dl_path, sizeof(dl_path), "/tmp/sb_p2_dl_%d.bin", (int)getpid());
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/chunked", (unsigned)mock.port);
    req.url = url;
    sb_http_download_t dl;
    assert(sb_http_download_to_file(http, &req, dl_path, 1024, &dl));
    assert(dl.status == 200 && dl.written == 11);
    size_t flen = 0;
    char *fbytes = sb_read_file(dl_path, 1024, &flen);
    assert(fbytes && flen == 11 && memcmp(fbytes, "hello world", 11) == 0);
    free(fbytes);
    unlink(dl_path);

    /* 6. Auth + InnerTube against mock server */
    char sess_path[128];
    snprintf(sess_path, sizeof(sess_path), "/tmp/sb_p2_sess_%d.json", (int)getpid());
    unlink(sess_path);
    sb_auth_t *auth = sb_auth_load(sess_path);
    assert(!sb_auth_is_signed_in(auth));

    sb_session_t s;
    sb_session_init(&s);
    assert(sb_session_add_cookie(&s, "SAPISID", "test_sapisid", ".youtube.com"));
    assert(sb_session_add_cookie(&s, "SID", "google_sid", ".google.com"));
    assert(sb_auth_replace_session(auth, &s, NULL));
    sb_session_free(&s);
    assert(sb_auth_is_signed_in(auth));

    struct stat st;
    assert(stat(sess_path, &st) == 0 && (st.st_mode & 0777) == 0600);

    /* SAPISIDHASH format */
    char shash[128];
    sb_auth_compute_sapisidhash("test_sapisid", "https://music.youtube.com", 1700000000ULL,
                                shash, sizeof(shash));
    assert(strncmp(shash, "SAPISIDHASH 1700000000_", 23) == 0);
    assert(strlen(shash) == 23 + 40);

    /* Cookie filtering */
    sb_buf_t chdr;
    sb_buf_init(&chdr);
    assert(sb_auth_cookie_header_for(auth, "music.youtube.com", &chdr));
    assert(strcmp(chdr.data, "SAPISID=test_sapisid") == 0);
    assert(sb_auth_cookie_header_for(auth, "accounts.google.com", &chdr));
    assert(strcmp(chdr.data, "SID=google_sid") == 0);
    sb_buf_free(&chdr);

    /* InnerTube POST + visitorData + Set-Cookie persistence */
    sb_innertube_t it;
    sb_innertube_init(&it, http, auth);
    char origin[64];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%u", (unsigned)mock.port);
    sb_innertube_set_origin(&it, origin);

    sb_arena_t arena;
    sb_arena_init(&arena, 8192);
    sb_json_t *jresp = NULL;
    sb_err_t err;
    assert(sb_innertube_call(&it, "search", "{\"query\":\"daft punk\"}", 5, &arena, &jresp, &err));
    assert(jresp != NULL);
    assert(strcmp(sb_json_str(sb_json_ptr(jresp, "/items/0"), ""), "ok") == 0);

    char *vd = sb_auth_get_visitor_data(auth);
    assert(vd && strcmp(vd, "VIS123") == 0);
    free(vd);

    /* Reload session from disk to confirm Set-Cookie + visitorData persisted */
    sb_auth_free(auth);
    auth = sb_auth_load(sess_path);
    vd = sb_auth_get_visitor_data(auth);
    assert(vd && strcmp(vd, "VIS123") == 0);
    free(vd);
    sb_buf_init(&chdr);
    assert(sb_auth_cookie_header_for(auth, "music.youtube.com", &chdr));
    assert(strstr(chdr.data, "__Secure-1PSIDTS=rotated_ts") != NULL);
    sb_buf_free(&chdr);

    /* Account switcher XSSI prefix stripping */
    it.auth = auth;
    sb_arena_reset(&arena);
    assert(sb_innertube_get_account_switcher(&it, 5, &arena, &jresp, &err));
    bool flag = false;
    assert(sb_json_as_bool(sb_json_ptr(jresp, "/data/actions/0/ok"), &flag) && flag);

    sb_arena_free(&arena);
    sb_auth_free(auth);
    unlink(sess_path);

    sb_http_sweep_idle(http);
    sb_http_free(http);

    mock.stop = 1;
    shutdown(lfd, SHUT_RDWR);
    close(lfd);
    pthread_join(th, NULL);
}

static void test_art_proxy(void) {
    assert(sb_art_validate_url("https://lh3.googleusercontent.com/abc=w544-h544", NULL));
    assert(!sb_art_validate_url("http://lh3.googleusercontent.com/abc", NULL));
    assert(!sb_art_validate_url("https://evil.example.com/tracker.png", NULL));
    assert(!sb_art_validate_url("file:///etc/passwd", NULL));

    char tmp_dir[128];
    snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/sb_p2_art_%d", (int)getpid());
    (void)sb_remove_tree(tmp_dir);

    sb_http_t *http = sb_http_new();
    sb_err_t err;
    sb_art_t *art = sb_art_start(tmp_dir, 1024 * 1024, 2, http, NULL, &err);
    assert(art != NULL);

    /* Pre-populate cached PNG for an allowlisted URL */
    const char *remote = "https://lh3.googleusercontent.com/test-cover=w240-h240";
    char key[41];
    sb_sha1_hex((const uint8_t *)remote, strlen(remote), key);
    char fpath[256];
    snprintf(fpath, sizeof(fpath), "%s/%s", tmp_dir, key);
    const uint8_t fake_png[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    assert(sb_write_atomic(fpath, fake_png, sizeof(fake_png), 0644));

    /* Rewrite JSON DOM in place */
    sb_arena_t arena;
    sb_arena_init(&arena, 8192);
    const char *src =
        "{\"title\":\"Demo\",\"thumb\":\"https://lh3.googleusercontent.com/test-cover=w240-h240\","
        "\"nested\":[{\"avatar\":\"https://lh3.googleusercontent.com/test-cover=w240-h240\","
        "\"other\":\"https://evil.example.com/x.png\"}]}";
    sb_json_t *dom = sb_json_parse(&arena, src, strlen(src), NULL, 0);
    assert(dom != NULL);
    sb_art_rewrite_json(art, &arena, dom);

    const char *proxied = sb_json_str(sb_json_obj_get(dom, "thumb"), "");
    assert(strncmp(proxied, sb_art_base_url(art), strlen(sb_art_base_url(art))) == 0);
    assert(strcmp(sb_json_str(sb_json_ptr(dom, "/nested/0/other"), ""),
                  "https://evil.example.com/x.png") == 0);

    /* Fetch proxied URL over loopback HTTP/1.1 */
    sb_http_req_t req = { .method = "GET", .url = proxied, .timeout_ms = 5000, .accept_gzip = false };
    sb_http_resp_t resp;
    assert(sb_http_send(http, &req, &resp));
    assert(resp.status == 200);
    assert(strcmp(sb_http_resp_header(&resp, "content-type"), "image/png") == 0);
    assert(resp.body.len == sizeof(fake_png));
    assert(memcmp(resp.body.data, fake_png, sizeof(fake_png)) == 0);
    sb_http_resp_free(&resp);

    /* Disallowed host -> 403 */
    char bad_url[256];
    snprintf(bad_url, sizeof(bad_url), "%s/art?u=https%%3A%%2F%%2Fevil.example.com%%2Fx.png",
             sb_art_base_url(art));
    req.url = bad_url;
    assert(sb_http_send(http, &req, &resp));
    assert(resp.status == 403);
    sb_http_resp_free(&resp);

    /* Clear cache */
    uint64_t removed = 0;
    assert(sb_art_clear(art, &removed, &err));
    assert(removed == 1);

    sb_arena_free(&arena);
    sb_art_free(art);
    sb_http_free(http);
    (void)sb_remove_tree(tmp_dir);
}

static void test_tls_psa_slot_capacity(void) {
    /* Each live TLS 1.3 connection holds 4 PSA key slots; ensure headroom for
     * concurrent HTTP pool + art proxy + player + InnerTube connections. */
    _Static_assert(MBEDTLS_PSA_KEY_SLOT_COUNT >= 256,
                   "MBEDTLS_PSA_KEY_SLOT_COUNT must be >= 256 for concurrent TLS 1.3");
    sb_tls_ctx_t *tls = sb_tls_ctx_new();
    assert(tls != NULL);
    char err[128] = {0};
    assert(sb_tls_ctx_ensure_init(tls, err, sizeof(err)));
    mbedtls_psa_stats_t stats;
    mbedtls_psa_get_stats(&stats);
    assert(stats.empty_slots >= 256);
    assert(stats.volatile_slots == 0);
    sb_tls_ctx_free(tls);
}

int main(void) {
    test_dns_local();
    test_url_and_gzip();
    test_http_and_innertube();
    test_art_proxy();
    test_tls_psa_slot_capacity();
    printf("test_phase2: ALL PASSED\n");
    return 0;
}
