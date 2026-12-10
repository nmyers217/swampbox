#include "net/art.h"

#include "core/config.h"
#include "core/log.h"
#include "core/sha1.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define ART_MAX_BYTES         (8U * 1024U * 1024U)
#define ART_FETCH_TIMEOUT_MS  12000U
#define ART_LRU_INTERVAL_MS   30000ULL
#define ART_KEEPALIVE_MS      30000ULL

static const char *const ART_ALLOWED_HOSTS[] = {
    "lh3.googleusercontent.com",
    "yt3.googleusercontent.com",
    "i.ytimg.com",
    "yt3.ggpht.com",
    "lh3.ggpht.com",
    "www.gstatic.com",
};

typedef struct inflight_node {
    char key[41];
    struct inflight_node *next;
} inflight_node_t;

struct sb_art {
    char dir[SB_PATH_MAX];
    char base_url[64];
    uint64_t max_bytes;
    size_t max_concurrency;
    sb_http_t *http;
    sb_loop_t *loop;
    int listen_fd;

    atomic_bool stopping;
    bool has_accept_thread;
    pthread_t accept_thread;

    pthread_mutex_t mu;
    pthread_cond_t cv;
    size_t active_fetches;
    size_t active_workers;
    inflight_node_t *inflight;

    bool lru_running;
    uint64_t last_lru_ms;
};

static bool art_is_stopping(void *ud) {
    sb_art_t *art = (sb_art_t *)ud;
    return atomic_load(&art->stopping);
}

bool sb_art_validate_url(const char *raw, sb_err_t *err) {
    char host[256];
    if (!raw || !sb_url_extract_https_host(raw, host, sizeof(host))) {
        sb_err_set(err, SB_ERR_ART_FORBIDDEN, "invalid or non-https url");
        return false;
    }
    for (size_t i = 0; i < sizeof(ART_ALLOWED_HOSTS) / sizeof(ART_ALLOWED_HOSTS[0]); i++) {
        if (strcasecmp(host, ART_ALLOWED_HOSTS[i]) == 0) {
            return true;
        }
    }
    sb_err_set(err, SB_ERR_ART_FORBIDDEN, "host not allowed: %s", host);
    return false;
}

static void unwrap_proxy_url(const char *input, sb_buf_t *out) {
    sb_buf_clear(out);
    if (!input) return;
    if (strncmp(input, "http://127.0.0.1:", 17) == 0) {
        const char *q = strstr(input + 17, "/art?u=");
        if (q) {
            if (sb_url_percent_decode_utf8(q + 7, out) && out->len > 0) {
                return;
            }
            sb_buf_clear(out);
        }
    }
    sb_buf_append_str(out, input);
}

bool sb_art_proxy_url(const sb_art_t *art, const char *remote, sb_buf_t *out) {
    if (!art || !remote || !out) return false;
    sb_buf_t unwrapped;
    sb_buf_init(&unwrapped);
    unwrap_proxy_url(remote, &unwrapped);
    if (!unwrapped.data || !sb_art_validate_url(unwrapped.data, NULL)) {
        sb_buf_free(&unwrapped);
        return false;
    }
    sb_buf_t enc;
    sb_buf_init(&enc);
    bool ok = sb_url_percent_encode_unreserved(unwrapped.data, &enc);
    sb_buf_free(&unwrapped);
    if (!ok) {
        sb_buf_free(&enc);
        return false;
    }
    sb_buf_clear(out);
    ok = sb_buf_appendf(out, "%s/art?u=%s", art->base_url, enc.data ? enc.data : "");
    sb_buf_free(&enc);
    return ok;
}

void sb_art_rewrite_json(const sb_art_t *art, sb_arena_t *arena, sb_json_t *root) {
    if (!art || !arena || !root) return;
    if (root->type == SB_JSON_OBJ) {
        sb_buf_t tmp;
        sb_buf_init(&tmp);
        for (size_t i = 0; i < root->u.obj.len; i++) {
            sb_json_kv_t *kv = &root->u.obj.entries[i];
            bool is_img_key = (kv->key_len == 5 && memcmp(kv->key, "thumb", 5) == 0) ||
                              (kv->key_len == 6 && memcmp(kv->key, "avatar", 6) == 0) ||
                              (kv->key_len == 3 && memcmp(kv->key, "art", 3) == 0) ||
                              (kv->key_len == 5 && memcmp(kv->key, "image", 5) == 0);
            if (is_img_key && kv->val && kv->val->type == SB_JSON_STR && kv->val->u.s.ptr) {
                if (sb_art_proxy_url(art, kv->val->u.s.ptr, &tmp)) {
                    char *dup = sb_arena_strndup(arena, tmp.data, tmp.len);
                    if (dup) {
                        kv->val->u.s.ptr = dup;
                        kv->val->u.s.len = tmp.len;
                    }
                    continue;
                }
            }
            sb_art_rewrite_json(art, arena, kv->val);
        }
        sb_buf_free(&tmp);
    } else if (root->type == SB_JSON_ARR) {
        for (size_t i = 0; i < root->u.arr.len; i++) {
            sb_art_rewrite_json(art, arena, root->u.arr.items[i]);
        }
    }
}

typedef struct {
    char path[SB_PATH_MAX];
    uint64_t size;
    time_t mtime;
} lru_file_t;

static int lru_cmp(const void *a, const void *b) {
    const lru_file_t *fa = (const lru_file_t *)a;
    const lru_file_t *fb = (const lru_file_t *)b;
    if (fa->mtime < fb->mtime) return -1;
    if (fa->mtime > fb->mtime) return 1;
    return 0;
}

static void enforce_lru_sync(const char *dir, uint64_t max_bytes) {
    if (max_bytes == 0) return;
    DIR *d = opendir(dir);
    if (!d) return;

    lru_file_t *files = NULL;
    size_t count = 0, cap = 0;
    uint64_t total = 0;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char full[SB_PATH_MAX];
        size_t dlen = strlen(dir);
        size_t nlen = strlen(de->d_name);
        if (dlen + 1 + nlen + 1 > sizeof(full)) continue;
        memcpy(full, dir, dlen);
        full[dlen] = '/';
        memcpy(full + dlen + 1, de->d_name, nlen + 1);

        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        total += (uint64_t)st.st_size;

        if (count == cap) {
            size_t nc = cap ? cap * 2 : 64;
            lru_file_t *p = realloc(files, nc * sizeof(*p));
            if (!p) break;
            files = p;
            cap = nc;
        }
        memcpy(files[count].path, full, dlen + 1 + nlen + 1);
        files[count].size = (uint64_t)st.st_size;
        files[count].mtime = st.st_mtime;
        count++;
    }
    closedir(d);

    if (total > max_bytes && count > 0) {
        qsort(files, count, sizeof(*files), lru_cmp);
        uint64_t target = (max_bytes * 8U) / 10U;
        for (size_t i = 0; i < count && total > target; i++) {
            if (unlink(files[i].path) == 0) {
                total = (total >= files[i].size) ? (total - files[i].size) : 0;
            }
        }
    }
    free(files);
}

static void *lru_worker_fn(void *arg) {
    sb_art_t *art = (sb_art_t *)arg;
    enforce_lru_sync(art->dir, art->max_bytes);
    pthread_mutex_lock(&art->mu);
    art->last_lru_ms = sb_monotonic_ms();
    art->lru_running = false;
    art->active_workers--;
    pthread_cond_broadcast(&art->cv);
    pthread_mutex_unlock(&art->mu);
    return NULL;
}

static void maybe_schedule_lru(sb_art_t *art) {
    uint64_t now = sb_monotonic_ms();
    pthread_mutex_lock(&art->mu);
    if (art->lru_running || atomic_load(&art->stopping) ||
        (art->last_lru_ms > 0 && (now - art->last_lru_ms) < ART_LRU_INTERVAL_MS)) {
        pthread_mutex_unlock(&art->mu);
        return;
    }
    art->lru_running = true;
    art->active_workers++;
    pthread_mutex_unlock(&art->mu);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    if (pthread_create(&th, &attr, lru_worker_fn, art) != 0) {
        pthread_mutex_lock(&art->mu);
        art->lru_running = false;
        art->active_workers--;
        pthread_cond_broadcast(&art->cv);
        pthread_mutex_unlock(&art->mu);
    }
    pthread_attr_destroy(&attr);
}

static bool inflight_contains(const sb_art_t *art, const char *key) {
    for (const inflight_node_t *n = art->inflight; n; n = n->next) {
        if (strcmp(n->key, key) == 0) return true;
    }
    return false;
}

static void inflight_remove(sb_art_t *art, const char *key) {
    inflight_node_t **pp = &art->inflight;
    while (*pp) {
        if (strcmp((*pp)->key, key) == 0) {
            inflight_node_t *victim = *pp;
            *pp = victim->next;
            free(victim);
            return;
        }
        pp = &(*pp)->next;
    }
}

static bool file_exists_regular(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool join_art_path(const char *dir, const char *key, char *out, size_t out_cap) {
    size_t dlen = strlen(dir);
    size_t klen = strlen(key);
    if (dlen + 1 + klen + 1 > out_cap) return false;
    memcpy(out, dir, dlen);
    out[dlen] = '/';
    memcpy(out + dlen + 1, key, klen + 1);
    return true;
}

bool sb_art_fetch_to_disk(sb_art_t *art, const char *raw_url,
                          char *path_out, size_t path_cap, sb_err_t *err) {
    if (!art || !raw_url || !path_out) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "invalid art arguments");
        return false;
    }

    sb_buf_t cand;
    sb_buf_init(&cand);
    unwrap_proxy_url(raw_url, &cand);
    if (!cand.data || !sb_art_validate_url(cand.data, err)) {
        sb_buf_free(&cand);
        return false;
    }

    char key[41];
    sb_sha1_hex((const uint8_t *)cand.data, cand.len, key);

    char path[SB_PATH_MAX];
    if (!join_art_path(art->dir, key, path, sizeof(path))) {
        sb_buf_free(&cand);
        sb_err_set(err, SB_ERR_ART_FAILED, "art cache path too long");
        return false;
    }

    if (file_exists_regular(path)) {
        sb_buf_free(&cand);
        if (strlen(path) + 1 > path_cap) return false;
        memcpy(path_out, path, strlen(path) + 1);
        return true;
    }

    /* Singleflight: wait if another thread is fetching the same key. */
    pthread_mutex_lock(&art->mu);
    for (;;) {
        if (atomic_load(&art->stopping)) {
            pthread_mutex_unlock(&art->mu);
            sb_buf_free(&cand);
            sb_err_set(err, SB_ERR_ART_FAILED, "art cache stopping");
            return false;
        }
        if (file_exists_regular(path)) {
            pthread_mutex_unlock(&art->mu);
            sb_buf_free(&cand);
            if (strlen(path) + 1 > path_cap) return false;
            memcpy(path_out, path, strlen(path) + 1);
            return true;
        }
        if (inflight_contains(art, key)) {
            pthread_cond_wait(&art->cv, &art->mu);
            continue;
        }
        inflight_node_t *node = calloc(1, sizeof(*node));
        if (!node) {
            pthread_mutex_unlock(&art->mu);
            sb_buf_free(&cand);
            sb_err_set(err, SB_ERR_ART_FAILED, "OOM");
            return false;
        }
        memcpy(node->key, key, 41);
        node->next = art->inflight;
        art->inflight = node;
        break;
    }

    /* Acquire concurrency permit. */
    while (art->active_fetches >= art->max_concurrency && !atomic_load(&art->stopping)) {
        pthread_cond_wait(&art->cv, &art->mu);
    }
    if (atomic_load(&art->stopping)) {
        inflight_remove(art, key);
        pthread_cond_broadcast(&art->cv);
        pthread_mutex_unlock(&art->mu);
        sb_buf_free(&cand);
        sb_err_set(err, SB_ERR_ART_FAILED, "art cache stopping");
        return false;
    }
    art->active_fetches++;
    pthread_mutex_unlock(&art->mu);

    char ua[64];
    snprintf(ua, sizeof(ua), "Swampbox/%s", SB_VERSION);
    sb_http_hdr_t hdrs[1] = { { .name = "User-Agent", .value = ua } };
    sb_http_req_t req = {
        .method = "GET",
        .url = cand.data,
        .headers = hdrs,
        .header_count = 1,
        .timeout_ms = ART_FETCH_TIMEOUT_MS,
        .max_bytes = ART_MAX_BYTES,
        .accept_gzip = false,
        .cancel_fn = art_is_stopping,
        .cancel_ud = art,
    };

    sb_http_resp_t resp;
    bool ok = sb_http_send(art->http, &req, &resp);
    if (!ok) {
        sb_err_set(err, SB_ERR_ART_FAILED, "fetch failed: %s", resp.error);
    } else if (!sb_http_resp_is_success(&resp)) {
        ok = false;
        sb_err_set(err, SB_ERR_ART_FAILED, "upstream HTTP %u", (unsigned)resp.status);
    } else if (resp.body.len == 0 || resp.body.len > ART_MAX_BYTES) {
        ok = false;
        sb_err_set(err, SB_ERR_ART_FAILED, "artwork body invalid size");
    } else {
        if (!sb_write_atomic(path, resp.body.data, resp.body.len, 0644)) {
            ok = false;
            sb_err_set(err, SB_ERR_ART_FAILED, "failed to store artwork");
        }
    }
    sb_http_resp_free(&resp);
    sb_buf_free(&cand);

    pthread_mutex_lock(&art->mu);
    art->active_fetches--;
    inflight_remove(art, key);
    pthread_cond_broadcast(&art->cv);
    pthread_mutex_unlock(&art->mu);

    if (!ok) return false;
    maybe_schedule_lru(art);
    if (strlen(path) + 1 > path_cap) return false;
    memcpy(path_out, path, strlen(path) + 1);
    return true;
}

bool sb_art_clear(sb_art_t *art, uint64_t *removed_out, sb_err_t *err) {
    if (!art) return false;
    DIR *d = opendir(art->dir);
    if (!d) {
        sb_err_set(err, SB_ERR_ART_FAILED, "cannot open art dir");
        return false;
    }
    uint64_t removed = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char full[SB_PATH_MAX];
        if (!join_art_path(art->dir, de->d_name, full, sizeof(full))) continue;
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && unlink(full) == 0) {
            removed++;
        }
    }
    closedir(d);
    if (removed_out) *removed_out = removed;
    return true;
}

static const char *sniff_content_type(const uint8_t *b, size_t len) {
    if (len >= 4 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G') {
        return "image/png";
    }
    if (len >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) {
        return "image/jpeg";
    }
    if (len >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0) {
        return "image/webp";
    }
    return "application/octet-stream";
}

static bool write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            if (poll(&pfd, 1, 5000) <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

static bool write_http_error(int fd, uint16_t status, const char *reason, const char *conn_hdr) {
    char resp[256];
    int n = snprintf(resp, sizeof(resp),
                     "HTTP/1.1 %u %s\r\nContent-Length: 0\r\nConnection: %s\r\n\r\n",
                     (unsigned)status, reason, conn_hdr);
    if (n <= 0 || (size_t)n >= sizeof(resp)) return false;
    return write_all_fd(fd, resp, (size_t)n);
}

typedef struct {
    sb_art_t *art;
    int fd;
} art_client_arg_t;

static int read_client_line(int fd, sb_art_t *art, uint8_t *rbuf, size_t *rpos, size_t *rlen,
                            size_t rcap, char *line, size_t line_cap) {
    size_t out_len = 0;
    uint64_t deadline = sb_monotonic_ms() + ART_KEEPALIVE_MS;

    for (;;) {
        while (*rpos < *rlen) {
            uint8_t ch = rbuf[(*rpos)++];
            if (ch == '\n') {
                while (out_len > 0 && line[out_len - 1] == '\r') out_len--;
                line[out_len] = '\0';
                return 1;
            }
            if (out_len + 1 < line_cap) {
                line[out_len++] = (char)ch;
            }
        }
        *rpos = *rlen = 0;

        if (atomic_load(&art->stopping)) return 0;
        uint64_t now = sb_monotonic_ms();
        if (now >= deadline) return 0;

        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int wait_ms = (int)(deadline - now);
        if (wait_ms > 200) wait_ms = 200;
        int rc = poll(&pfd, 1, wait_ms);
        if (rc == 0) continue;
        if (rc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t n = recv(fd, rbuf, rcap, 0);
        if (n <= 0) return (n == 0 && out_len == 0) ? 0 : -1;
        *rlen = (size_t)n;
    }
}

static void *art_client_thread(void *arg) {
    art_client_arg_t *ca = (art_client_arg_t *)arg;
    sb_art_t *art = ca->art;
    int fd = ca->fd;
    free(ca);

    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    uint8_t rbuf[4096];
    size_t rpos = 0, rlen = 0;
    char req_line[4096];
    char hdr_line[2048];

    while (!atomic_load(&art->stopping)) {
        int r = read_client_line(fd, art, rbuf, &rpos, &rlen, sizeof(rbuf),
                                 req_line, sizeof(req_line));
        if (r <= 0 || req_line[0] == '\0') break;

        bool close_after = (strstr(req_line, "HTTP/1.0") != NULL);
        for (int i = 0; i < 64; i++) {
            int hr = read_client_line(fd, art, rbuf, &rpos, &rlen, sizeof(rbuf),
                                      hdr_line, sizeof(hdr_line));
            if (hr <= 0 || hdr_line[0] == '\0') break;
            char *colon = strchr(hdr_line, ':');
            if (colon) {
                *colon = '\0';
                if (strcasecmp(hdr_line, "connection") == 0) {
                    const char *v = colon + 1;
                    if (strcasestr(v, "close") != NULL) {
                        close_after = true;
                    }
                }
            }
        }

        char *sp1 = strchr(req_line, ' ');
        char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
        const char *method = req_line;
        const char *target = "";
        if (sp1) {
            *sp1 = '\0';
            target = sp1 + 1;
            if (sp2) *sp2 = '\0';
        }
        const char *conn_hdr = close_after ? "close" : "keep-alive";

        bool ok = true;
        if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
            ok = write_http_error(fd, 405, "Method Not Allowed", conn_hdr);
        } else if (strncmp(target, "/art?u=", 7) == 0) {
            sb_buf_t decoded;
            sb_buf_init(&decoded);
            if (sb_url_percent_decode_utf8(target + 7, &decoded) && decoded.len > 0) {
                char disk_path[SB_PATH_MAX];
                sb_err_t ferr;
                sb_err_clear(&ferr);
                if (sb_art_fetch_to_disk(art, decoded.data, disk_path, sizeof(disk_path), &ferr)) {
                    size_t flen = 0;
                    char *bytes = sb_read_file(disk_path, ART_MAX_BYTES, &flen);
                    if (bytes) {
                        const char *ctype = sniff_content_type((const uint8_t *)bytes, flen);
                        char head[384];
                        int hn = snprintf(head, sizeof(head),
                                          "HTTP/1.1 200 OK\r\n"
                                          "Content-Type: %s\r\n"
                                          "Content-Length: %zu\r\n"
                                          "Cache-Control: public, max-age=86400\r\n"
                                          "Connection: %s\r\n\r\n",
                                          ctype, flen, conn_hdr);
                        ok = (hn > 0 && (size_t)hn < sizeof(head)) &&
                             write_all_fd(fd, head, (size_t)hn);
                        if (ok && strcmp(method, "GET") == 0 && flen > 0) {
                            ok = write_all_fd(fd, bytes, flen);
                        }
                        free(bytes);
                    } else {
                        ok = write_http_error(fd, 500, "Read Error", conn_hdr);
                    }
                } else if (ferr.code == SB_ERR_ART_FORBIDDEN) {
                    ok = write_http_error(fd, 403, "Forbidden", conn_hdr);
                } else {
                    ok = write_http_error(fd, 502, "Bad Gateway", conn_hdr);
                }
            } else {
                ok = write_http_error(fd, 400, "Bad Request", conn_hdr);
            }
            sb_buf_free(&decoded);
        } else {
            ok = write_http_error(fd, 404, "Not Found", conn_hdr);
        }

        if (!ok || close_after) break;
    }

    close(fd);
    pthread_mutex_lock(&art->mu);
    art->active_workers--;
    pthread_cond_broadcast(&art->cv);
    pthread_mutex_unlock(&art->mu);
    return NULL;
}

static void spawn_art_client(sb_art_t *art, int cfd) {
    art_client_arg_t *ca = malloc(sizeof(*ca));
    if (!ca) {
        close(cfd);
        return;
    }
    ca->art = art;
    ca->fd = cfd;

    pthread_mutex_lock(&art->mu);
    if (atomic_load(&art->stopping)) {
        pthread_mutex_unlock(&art->mu);
        close(cfd);
        free(ca);
        return;
    }
    art->active_workers++;
    pthread_mutex_unlock(&art->mu);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    if (pthread_create(&th, &attr, art_client_thread, ca) != 0) {
        pthread_mutex_lock(&art->mu);
        art->active_workers--;
        pthread_cond_broadcast(&art->cv);
        pthread_mutex_unlock(&art->mu);
        close(cfd);
        free(ca);
    }
    pthread_attr_destroy(&attr);
}

static void on_art_listen_readable(sb_loop_t *loop, int fd, uint32_t events, void *ud) {
    (void)loop;
    (void)events;
    sb_art_t *art = (sb_art_t *)ud;
    for (;;) {
        int cfd = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            break;
        }
        spawn_art_client(art, cfd);
    }
}

static void *art_accept_thread(void *arg) {
    sb_art_t *art = (sb_art_t *)arg;
    while (!atomic_load(&art->stopping)) {
        struct pollfd pfd = { .fd = art->listen_fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, 100);
        if (rc <= 0) continue;
        for (;;) {
            int cfd = accept4(art->listen_fd, NULL, NULL, SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                break;
            }
            spawn_art_client(art, cfd);
        }
    }
    return NULL;
}

sb_art_t *sb_art_start(const char *dir, uint64_t max_bytes, size_t max_concurrency,
                       sb_http_t *http, sb_loop_t *loop, sb_err_t *err) {
    if (!dir || !http) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "invalid art_start args");
        return NULL;
    }
    if (!sb_mkdir_p(dir, 0755)) {
        sb_err_set(err, SB_ERR_ART_FAILED, "failed to create art cache dir");
        return NULL;
    }

    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        sb_err_set(err, SB_ERR_ART_FAILED, "art socket failed");
        return NULL;
    }
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;

    if (bind(lfd, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(lfd, 64) != 0) {
        close(lfd);
        sb_err_set(err, SB_ERR_ART_FAILED, "art bind/listen failed");
        return NULL;
    }

    socklen_t slen = sizeof(sin);
    if (getsockname(lfd, (struct sockaddr *)&sin, &slen) != 0) {
        close(lfd);
        sb_err_set(err, SB_ERR_ART_FAILED, "art getsockname failed");
        return NULL;
    }

    sb_art_t *art = calloc(1, sizeof(*art));
    if (!art) {
        close(lfd);
        return NULL;
    }
    snprintf(art->dir, sizeof(art->dir), "%s", dir);
    snprintf(art->base_url, sizeof(art->base_url), "http://127.0.0.1:%u",
             (unsigned)ntohs(sin.sin_port));
    art->max_bytes = max_bytes;
    art->max_concurrency = max_concurrency > 0 ? max_concurrency : 4;
    art->http = http;
    art->loop = loop;
    art->listen_fd = lfd;
    atomic_init(&art->stopping, false);
    pthread_mutex_init(&art->mu, NULL);
    pthread_cond_init(&art->cv, NULL);

    if (loop) {
        if (!sb_loop_add_fd(loop, lfd, SB_EV_READ, on_art_listen_readable, art)) {
            sb_art_free(art);
            sb_err_set(err, SB_ERR_ART_FAILED, "failed to add art fd to loop");
            return NULL;
        }
    } else {
        pthread_attr_t aattr;
        pthread_attr_init(&aattr);
        pthread_attr_setstacksize(&aattr, 256 * 1024);
        int arc = pthread_create(&art->accept_thread, &aattr, art_accept_thread, art);
        pthread_attr_destroy(&aattr);
        if (arc != 0) {
            sb_art_free(art);
            sb_err_set(err, SB_ERR_ART_FAILED, "failed to spawn art accept thread");
            return NULL;
        }
        art->has_accept_thread = true;
    }

    return art;
}

void sb_art_free(sb_art_t *art) {
    if (!art) return;
    atomic_store(&art->stopping, true);

    if (art->loop && art->listen_fd >= 0) {
        sb_loop_del_fd(art->loop, art->listen_fd);
    }
    if (art->has_accept_thread) {
        pthread_join(art->accept_thread, NULL);
        art->has_accept_thread = false;
    }
    if (art->listen_fd >= 0) {
        close(art->listen_fd);
        art->listen_fd = -1;
    }

    pthread_mutex_lock(&art->mu);
    pthread_cond_broadcast(&art->cv);
    while (art->active_workers > 0) {
        pthread_cond_wait(&art->cv, &art->mu);
    }
    while (art->inflight) {
        inflight_node_t *n = art->inflight;
        art->inflight = n->next;
        free(n);
    }
    pthread_mutex_unlock(&art->mu);

    pthread_cond_destroy(&art->cv);
    pthread_mutex_destroy(&art->mu);
    free(art);
}

const char *sb_art_base_url(const sb_art_t *art) {
    return art ? art->base_url : "";
}
