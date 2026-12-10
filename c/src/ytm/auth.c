#include "ytm/auth.h"

#include "core/config.h"
#include "core/json.h"
#include "core/log.h"
#include "core/sha1.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define GOOGLE_SIGNIN_URL "https://accounts.google.com/ServiceLogin?service=youtube&uilel=3&passive=true&continue=https%3A%2F%2Fmusic.youtube.com%2F"

struct sb_auth {
    char path[SB_PATH_MAX];
    pthread_mutex_t mu;
    sb_session_t session;
};

static char *xstrdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

void sb_cookie_free(sb_cookie_t *c) {
    if (!c) return;
    free(c->name);
    free(c->value);
    free(c->domain);
    c->name = c->value = c->domain = NULL;
}

void sb_session_init(sb_session_t *s) {
    memset(s, 0, sizeof(*s));
    s->auth_user = xstrdup("0");
}

void sb_session_free(sb_session_t *s) {
    if (!s) return;
    for (size_t i = 0; i < s->cookie_count; i++) {
        sb_cookie_free(&s->cookies[i]);
    }
    free(s->cookies);
    free(s->page_id);
    free(s->auth_user);
    free(s->visitor_data);
    memset(s, 0, sizeof(*s));
}

bool sb_session_add_cookie(sb_session_t *s, const char *name, const char *value, const char *domain) {
    if (!s || !name || !*name) return false;
    sb_cookie_t *p = realloc(s->cookies, (s->cookie_count + 1) * sizeof(*p));
    if (!p) return false;
    s->cookies = p;
    sb_cookie_t *c = &s->cookies[s->cookie_count];
    c->name = xstrdup(name);
    c->value = xstrdup(value ? value : "");
    c->domain = xstrdup(domain ? domain : "");
    if (!c->name || !c->value || !c->domain) {
        sb_cookie_free(c);
        return false;
    }
    s->cookie_count++;
    return true;
}

bool sb_session_clone(const sb_session_t *src, sb_session_t *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->auth_user = xstrdup((src->auth_user && *src->auth_user) ? src->auth_user : "0");
    if (src->page_id) dst->page_id = xstrdup(src->page_id);
    if (src->visitor_data) dst->visitor_data = xstrdup(src->visitor_data);
    for (size_t i = 0; i < src->cookie_count; i++) {
        if (!sb_session_add_cookie(dst, src->cookies[i].name, src->cookies[i].value,
                                   src->cookies[i].domain)) {
            sb_session_free(dst);
            return false;
        }
    }
    return true;
}

void sb_hdr_builder_init(sb_hdr_builder_t *b) {
    memset(b, 0, sizeof(*b));
}

void sb_hdr_builder_free(sb_hdr_builder_t *b) {
    if (!b) return;
    for (size_t i = 0; i < b->count; i++) {
        free(b->items[i].name);
        free(b->items[i].value);
    }
    free(b->items);
    memset(b, 0, sizeof(*b));
}

bool sb_hdr_builder_add(sb_hdr_builder_t *b, const char *name, const char *value) {
    if (!b || !name || !value) return false;
    if (b->count == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 12;
        sb_http_hdr_t *p = realloc(b->items, nc * sizeof(*p));
        if (!p) return false;
        b->items = p;
        b->cap = nc;
    }
    char *k = xstrdup(name);
    char *v = xstrdup(value);
    if (!k || !v) {
        free(k);
        free(v);
        return false;
    }
    b->items[b->count].name = k;
    b->items[b->count].value = v;
    b->count++;
    return true;
}

static const char *strip_dot(const char *d) {
    while (d && *d == '.') d++;
    return d ? d : "";
}

static bool domains_equivalent(const char *a, const char *b) {
    return strcasecmp(strip_dot(a), strip_dot(b)) == 0;
}

static bool host_matches_domain(const char *host, const char *domain) {
    const char *d = strip_dot(domain);
    size_t hlen = strlen(host);
    size_t dlen = strlen(d);
    if (dlen == 0 || hlen < dlen) return false;
    if (hlen == dlen) return strcasecmp(host, d) == 0;
    return host[hlen - dlen - 1] == '.' && strcasecmp(host + hlen - dlen, d) == 0;
}

static const char *find_sapisid(const sb_session_t *s) {
    for (size_t i = 0; i < s->cookie_count; i++) {
        const sb_cookie_t *c = &s->cookies[i];
        if (c->domain && strstr(c->domain, "youtube.com") != NULL &&
            c->name && (strcmp(c->name, "SAPISID") == 0 || strcmp(c->name, "__Secure-3PAPISID") == 0) &&
            c->value && c->value[0] != '\0') {
            return c->value;
        }
    }
    return NULL;
}

void sb_auth_compute_sapisidhash(const char *sapisid, const char *origin, uint64_t ts_secs,
                                 char *out, size_t out_cap) {
    sb_buf_t msg;
    sb_buf_init(&msg);
    sb_buf_appendf(&msg, "%llu %s %s", (unsigned long long)ts_secs, sapisid, origin);
    char hex[41];
    sb_sha1_hex((const uint8_t *)(msg.data ? msg.data : ""), msg.len, hex);
    sb_buf_free(&msg);
    snprintf(out, out_cap, "SAPISIDHASH %llu_%s", (unsigned long long)ts_secs, hex);
}

bool sb_auth_parse_set_cookie(const char *raw, const char *default_domain, sb_cookie_t *out) {
    memset(out, 0, sizeof(*out));
    if (!raw) return false;

    const char *semi = strchr(raw, ';');
    size_t first_len = semi ? (size_t)(semi - raw) : strlen(raw);
    const char *eq = memchr(raw, '=', first_len);
    if (!eq) return false;

    const char *ns = raw;
    const char *ne = eq;
    while (ns < ne && isspace((unsigned char)*ns)) ns++;
    while (ne > ns && isspace((unsigned char)ne[-1])) ne--;
    if (ns == ne) return false;

    const char *vs = eq + 1;
    const char *ve = raw + first_len;
    while (vs < ve && isspace((unsigned char)*vs)) vs++;
    while (ve > vs && isspace((unsigned char)ve[-1])) ve--;

    const char *ds = default_domain ? default_domain : "";
    size_t dlen = strlen(ds);

    const char *p = semi ? (semi + 1) : NULL;
    while (p && *p) {
        const char *next = strchr(p, ';');
        size_t alen = next ? (size_t)(next - p) : strlen(p);
        const char *aeq = memchr(p, '=', alen);
        if (aeq) {
            const char *ks = p;
            const char *ke = aeq;
            while (ks < ke && isspace((unsigned char)*ks)) ks++;
            while (ke > ks && isspace((unsigned char)ke[-1])) ke--;
            if ((size_t)(ke - ks) == 6 && strncasecmp(ks, "domain", 6) == 0) {
                const char *avs = aeq + 1;
                const char *ave = p + alen;
                while (avs < ave && isspace((unsigned char)*avs)) avs++;
                while (ave > avs && isspace((unsigned char)ave[-1])) ave--;
                if (ave > avs) {
                    ds = avs;
                    dlen = (size_t)(ave - avs);
                    break;
                }
            }
        }
        p = next ? (next + 1) : NULL;
    }

    size_t nlen = (size_t)(ne - ns);
    size_t vlen = (size_t)(ve - vs);
    out->name = malloc(nlen + 1);
    out->value = malloc(vlen + 1);
    out->domain = malloc(dlen + 1);
    if (!out->name || !out->value || !out->domain) {
        sb_cookie_free(out);
        return false;
    }
    memcpy(out->name, ns, nlen);
    out->name[nlen] = '\0';
    memcpy(out->value, vs, vlen);
    out->value[vlen] = '\0';
    memcpy(out->domain, ds, dlen);
    out->domain[dlen] = '\0';
    return true;
}

static bool persist_session_locked(const sb_auth_t *auth, sb_err_t *err) {
    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, true);

    sb_jw_obj_begin(&jw);
    sb_jw_key(&jw, "cookies");
    sb_jw_arr_begin(&jw);
    for (size_t i = 0; i < auth->session.cookie_count; i++) {
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "name", auth->session.cookies[i].name);
        sb_jw_kv_str(&jw, "value", auth->session.cookies[i].value);
        sb_jw_kv_str(&jw, "domain", auth->session.cookies[i].domain);
        sb_jw_obj_end(&jw);
    }
    sb_jw_arr_end(&jw);

    if (auth->session.page_id) sb_jw_kv_str(&jw, "page_id", auth->session.page_id);
    else sb_jw_kv_null(&jw, "page_id");

    sb_jw_kv_str(&jw, "auth_user",
                 (auth->session.auth_user && *auth->session.auth_user) ? auth->session.auth_user : "0");

    if (auth->session.visitor_data) sb_jw_kv_str(&jw, "visitor_data", auth->session.visitor_data);
    else sb_jw_kv_null(&jw, "visitor_data");

    sb_jw_obj_end(&jw);

    bool ok = !jw.failed && sb_write_atomic(auth->path, out.data, out.len, 0600);
    sb_buf_free(&out);
    if (!ok) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to persist session.json");
    }
    return ok;
}

sb_auth_t *sb_auth_load(const char *session_path) {
    sb_auth_t *auth = calloc(1, sizeof(*auth));
    if (!auth) return NULL;
    snprintf(auth->path, sizeof(auth->path), "%s", session_path ? session_path : "");
    pthread_mutex_init(&auth->mu, NULL);
    sb_session_init(&auth->session);

    if (!session_path || !*session_path) return auth;

    size_t len = 0;
    char *raw = sb_read_file(session_path, 4 * 1024 * 1024, &len);
    if (!raw) return auth;

    sb_arena_t arena;
    sb_arena_init(&arena, 8192);
    sb_json_t *root = sb_json_parse(&arena, raw, len, NULL, 0);
    if (root && root->type == SB_JSON_OBJ) {
        const sb_json_t *cookies = sb_json_obj_get(root, "cookies");
        if (cookies && cookies->type == SB_JSON_ARR) {
            for (size_t i = 0; i < cookies->u.arr.len; i++) {
                const sb_json_t *c = cookies->u.arr.items[i];
                const char *n = sb_json_str(sb_json_obj_get(c, "name"), "");
                const char *v = sb_json_str(sb_json_obj_get(c, "value"), "");
                const char *d = sb_json_str(sb_json_obj_get(c, "domain"), "");
                if (*n) sb_session_add_cookie(&auth->session, n, v, d);
            }
        }
        const char *pid = NULL;
        if (sb_json_as_str(sb_json_obj_get(root, "page_id"), &pid, NULL) && *pid) {
            auth->session.page_id = xstrdup(pid);
        }
        const char *au = NULL;
        if (sb_json_as_str(sb_json_obj_get(root, "auth_user"), &au, NULL) && *au) {
            free(auth->session.auth_user);
            auth->session.auth_user = xstrdup(au);
        }
        const char *vd = NULL;
        if (sb_json_as_str(sb_json_obj_get(root, "visitor_data"), &vd, NULL) && *vd) {
            auth->session.visitor_data = xstrdup(vd);
        }
    }
    sb_arena_free(&arena);
    free(raw);
    return auth;
}

void sb_auth_free(sb_auth_t *auth) {
    if (!auth) return;
    pthread_mutex_destroy(&auth->mu);
    sb_session_free(&auth->session);
    free(auth);
}

bool sb_auth_is_signed_in(sb_auth_t *auth) {
    if (!auth) return false;
    pthread_mutex_lock(&auth->mu);
    bool signed_in = find_sapisid(&auth->session) != NULL;
    pthread_mutex_unlock(&auth->mu);
    return signed_in;
}

char *sb_auth_get_page_id(sb_auth_t *auth) {
    if (!auth) return NULL;
    pthread_mutex_lock(&auth->mu);
    char *r = auth->session.page_id ? xstrdup(auth->session.page_id) : NULL;
    pthread_mutex_unlock(&auth->mu);
    return r;
}

char *sb_auth_get_visitor_data(sb_auth_t *auth) {
    if (!auth) return NULL;
    pthread_mutex_lock(&auth->mu);
    char *r = auth->session.visitor_data ? xstrdup(auth->session.visitor_data) : NULL;
    pthread_mutex_unlock(&auth->mu);
    return r;
}

bool sb_auth_set_page_id(sb_auth_t *auth, const char *page_id, sb_err_t *err) {
    if (!auth) return false;
    char *cleaned = NULL;
    if (page_id) {
        while (*page_id && isspace((unsigned char)*page_id)) page_id++;
        size_t len = strlen(page_id);
        while (len > 0 && isspace((unsigned char)page_id[len - 1])) len--;
        if (len > 0) {
            cleaned = malloc(len + 1);
            if (!cleaned) return false;
            memcpy(cleaned, page_id, len);
            cleaned[len] = '\0';
        }
    }
    pthread_mutex_lock(&auth->mu);
    free(auth->session.page_id);
    auth->session.page_id = cleaned;
    bool ok = persist_session_locked(auth, err);
    pthread_mutex_unlock(&auth->mu);
    return ok;
}

void sb_auth_set_visitor_data(sb_auth_t *auth, const char *visitor) {
    if (!auth || !visitor || !*visitor) return;
    pthread_mutex_lock(&auth->mu);
    if (!auth->session.visitor_data || strcmp(auth->session.visitor_data, visitor) != 0) {
        free(auth->session.visitor_data);
        auth->session.visitor_data = xstrdup(visitor);
        (void)persist_session_locked(auth, NULL);
    }
    pthread_mutex_unlock(&auth->mu);
}

bool sb_auth_replace_session(sb_auth_t *auth, const sb_session_t *session, sb_err_t *err) {
    if (!auth || !session) return false;
    sb_session_t copy;
    if (!sb_session_clone(session, &copy)) {
        sb_err_set(err, SB_ERR_INTERNAL, "OOM cloning session");
        return false;
    }
    pthread_mutex_lock(&auth->mu);
    sb_session_free(&auth->session);
    auth->session = copy;
    bool ok = persist_session_locked(auth, err);
    pthread_mutex_unlock(&auth->mu);
    return ok;
}

bool sb_auth_clear(sb_auth_t *auth, sb_err_t *err) {
    if (!auth) return false;
    pthread_mutex_lock(&auth->mu);
    sb_session_free(&auth->session);
    sb_session_init(&auth->session);
    if (auth->path[0] && unlink(auth->path) != 0 && errno != ENOENT) {
        pthread_mutex_unlock(&auth->mu);
        sb_err_set(err, SB_ERR_INTERNAL, "failed to delete session.json");
        return false;
    }
    pthread_mutex_unlock(&auth->mu);
    return true;
}

typedef struct {
    const char *name;
    const char *value;
} kv_ref_t;

static int kv_ref_cmp(const void *a, const void *b) {
    return strcmp(((const kv_ref_t *)a)->name, ((const kv_ref_t *)b)->name);
}

static bool build_cookie_header_locked(const sb_session_t *s, const char *host, sb_buf_t *out) {
    sb_buf_clear(out);
    if (s->cookie_count == 0) return true;

    kv_ref_t *refs = calloc(s->cookie_count, sizeof(*refs));
    if (!refs) return false;
    size_t n = 0;

    for (size_t i = 0; i < s->cookie_count; i++) {
        const sb_cookie_t *c = &s->cookies[i];
        if (!host_matches_domain(host, c->domain)) continue;
        bool replaced = false;
        for (size_t j = 0; j < n; j++) {
            if (strcmp(refs[j].name, c->name) == 0) {
                refs[j].value = c->value;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            refs[n].name = c->name;
            refs[n].value = c->value;
            n++;
        }
    }

    if (n > 1) qsort(refs, n, sizeof(*refs), kv_ref_cmp);
    bool ok = true;
    for (size_t i = 0; i < n && ok; i++) {
        if (i > 0) ok = sb_buf_append_str(out, "; ");
        if (ok) ok = sb_buf_appendf(out, "%s=%s", refs[i].name, refs[i].value);
    }
    free(refs);
    return ok;
}

bool sb_auth_cookie_header_for(sb_auth_t *auth, const char *host, sb_buf_t *out) {
    if (!auth || !host || !out) return false;
    pthread_mutex_lock(&auth->mu);
    bool ok = build_cookie_header_locked(&auth->session, host, out);
    pthread_mutex_unlock(&auth->mu);
    return ok;
}

size_t sb_auth_merge_set_cookies(sb_auth_t *auth, const char *default_domain,
                                 const sb_http_resp_t *resp) {
    if (!auth || !resp) return 0;

    sb_cookie_t *updates = NULL;
    size_t count = 0;
    for (size_t i = 0; i < resp->header_count; i++) {
        if (strcasecmp(resp->headers[i].name, "set-cookie") != 0) continue;
        sb_cookie_t parsed;
        if (sb_auth_parse_set_cookie(resp->headers[i].value, default_domain, &parsed)) {
            sb_cookie_t *p = realloc(updates, (count + 1) * sizeof(*p));
            if (!p) {
                sb_cookie_free(&parsed);
                break;
            }
            updates = p;
            updates[count++] = parsed;
        }
    }
    if (count == 0) return 0;

    pthread_mutex_lock(&auth->mu);
    for (size_t i = 0; i < count; i++) {
        bool found = false;
        for (size_t j = 0; j < auth->session.cookie_count; j++) {
            sb_cookie_t *ex = &auth->session.cookies[j];
            if (strcmp(ex->name, updates[i].name) == 0 &&
                domains_equivalent(ex->domain, updates[i].domain)) {
                free(ex->value);
                ex->value = updates[i].value;
                updates[i].value = NULL;
                found = true;
                break;
            }
        }
        if (!found) {
            sb_session_add_cookie(&auth->session, updates[i].name, updates[i].value, updates[i].domain);
        }
        sb_cookie_free(&updates[i]);
    }
    free(updates);
    (void)persist_session_locked(auth, NULL);
    pthread_mutex_unlock(&auth->mu);
    return count;
}

bool sb_auth_apply_ytm_headers(sb_auth_t *auth, sb_hdr_builder_t *hb, bool include_page_id) {
    if (!auth || !hb) return false;
    if (!sb_hdr_builder_add(hb, "User-Agent", SB_CHROME_UA) ||
        !sb_hdr_builder_add(hb, "Origin", SB_YTM_ORIGIN) ||
        !sb_hdr_builder_add(hb, "Referer", SB_YTM_ORIGIN "/")) {
        return false;
    }

    sb_buf_t cookies;
    sb_buf_init(&cookies);
    pthread_mutex_lock(&auth->mu);
    build_cookie_header_locked(&auth->session, "music.youtube.com", &cookies);
    if (cookies.len > 0) {
        sb_hdr_builder_add(hb, "Cookie", cookies.data);
    }
    const char *sapisid = find_sapisid(&auth->session);
    if (sapisid) {
        char auth_hdr[128];
        sb_auth_compute_sapisidhash(sapisid, SB_YTM_ORIGIN, sb_now_ms() / 1000ULL,
                                    auth_hdr, sizeof(auth_hdr));
        sb_hdr_builder_add(hb, "Authorization", auth_hdr);
        sb_hdr_builder_add(hb, "X-Goog-AuthUser",
                           (auth->session.auth_user && *auth->session.auth_user)
                               ? auth->session.auth_user
                               : "0");
        if (include_page_id && auth->session.page_id && *auth->session.page_id) {
            sb_hdr_builder_add(hb, "X-Goog-PageId", auth->session.page_id);
        }
    }
    pthread_mutex_unlock(&auth->mu);
    sb_buf_free(&cookies);
    return true;
}

bool sb_auth_rotate_cookies(sb_auth_t *auth, sb_http_t *http, size_t *updated_out, sb_err_t *err) {
    if (updated_out) *updated_out = 0;
    if (!auth || !http) return false;
    if (!sb_auth_is_signed_in(auth)) return true;

    sb_buf_t gcookies;
    sb_buf_init(&gcookies);
    sb_auth_cookie_header_for(auth, "accounts.google.com", &gcookies);
    if (gcookies.len == 0) {
        sb_buf_free(&gcookies);
        return true;
    }

    sb_hdr_builder_t hb;
    sb_hdr_builder_init(&hb);
    sb_hdr_builder_add(&hb, "User-Agent", SB_CHROME_UA);
    sb_hdr_builder_add(&hb, "Cookie", gcookies.data);
    sb_hdr_builder_add(&hb, "Content-Type", "application/json");
    sb_hdr_builder_add(&hb, "Origin", "https://accounts.google.com");
    sb_hdr_builder_add(&hb, "Referer", "https://accounts.google.com/");
    sb_buf_free(&gcookies);

    static const char body[] = "[000,\"-0\"]";
    sb_http_req_t req = {
        .method = "POST",
        .url = "https://accounts.google.com/RotateCookies",
        .headers = hb.items,
        .header_count = hb.count,
        .body = body,
        .body_len = sizeof(body) - 1,
        .timeout_ms = 15000U,
        .accept_gzip = true,
    };

    sb_http_resp_t resp;
    bool ok = sb_http_send(http, &req, &resp);
    sb_hdr_builder_free(&hb);
    if (!ok) {
        sb_err_set(err, SB_ERR_INTERNAL, "RotateCookies: %s", resp.error);
        sb_http_resp_free(&resp);
        return false;
    }
    size_t updated = sb_auth_merge_set_cookies(auth, ".google.com", &resp);
    SB_DEBUG("auth", "RotateCookies -> HTTP %u, updated %zu cookies", (unsigned)resp.status, updated);
    sb_http_resp_free(&resp);
    if (updated_out) *updated_out = updated;
    return true;
}

/* ---------- Chromium OAuth-like login popup + headless CDP cookie grab ---------- */

static void terminate_pid(pid_t pid) {
    if (pid <= 0) return;
    (void)kill(pid, SIGTERM);
    uint64_t dl = sb_monotonic_ms() + 3000ULL;
    while (sb_monotonic_ms() < dl) {
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) return;
        usleep(50000);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, NULL, 0);
}

static bool bytes_contains(const uint8_t *hay, size_t hlen, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hlen < nlen) return false;
    return memmem(hay, hlen, needle, nlen) != NULL;
}

static bool has_youtube_sapisid_in_profile(const char *profile_dir) {
    static const char *const RELS[] = {
        "Default/Cookies",
        "Default/Cookies-wal",
        "Default/Network/Cookies",
        "Default/Network/Cookies-wal",
    };
    bool saw_yt = false, saw_sap = false;
    for (size_t i = 0; i < 4; i++) {
        char path[SB_PATH_MAX];
        int w = snprintf(path, sizeof(path), "%s/%s", profile_dir, RELS[i]);
        if (w <= 0 || (size_t)w >= sizeof(path)) continue;
        size_t len = 0;
        char *data = sb_read_file(path, 8 * 1024 * 1024, &len);
        if (!data) continue;
        saw_yt |= bytes_contains((const uint8_t *)data, len, ".youtube.com");
        saw_sap |= bytes_contains((const uint8_t *)data, len, "SAPISID") ||
                   bytes_contains((const uint8_t *)data, len, "__Secure-3PAPISID");
        free(data);
        if (saw_yt && saw_sap) return true;
    }
    return false;
}

static bool popup_landed_on_ytm(pid_t popup_pid) {
    if (popup_pid <= 0) return false;
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(pfd[0]);
        close(pfd[1]);
        char *argv[] = { "hyprctl", "clients", "-j", NULL };
        execvp("hyprctl", argv);
        _exit(127);
    }
    close(pfd[1]);

    sb_buf_t out;
    sb_buf_init(&out);
    char tmp[4096];
    for (;;) {
        ssize_t n = read(pfd[0], tmp, sizeof(tmp));
        if (n <= 0) break;
        if (out.len + (size_t)n > 1024 * 1024) break;
        sb_buf_append(&out, tmp, (size_t)n);
    }
    close(pfd[0]);
    int st = 0;
    (void)waitpid(pid, &st, 0);

    bool landed = false;
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0 && out.len > 0) {
        sb_arena_t arena;
        sb_arena_init(&arena, 8192);
        sb_json_t *arr = sb_json_parse(&arena, out.data, out.len, NULL, 0);
        if (arr && arr->type == SB_JSON_ARR) {
            for (size_t i = 0; i < arr->u.arr.len; i++) {
                const sb_json_t *c = arr->u.arr.items[i];
                int64_t cpid = 0;
                const char *title = NULL;
                if (sb_json_as_i64(sb_json_obj_get(c, "pid"), &cpid) &&
                    cpid == (int64_t)popup_pid &&
                    sb_json_as_str(sb_json_obj_get(c, "title"), &title, NULL) &&
                    strstr(title, "YouTube Music") != NULL) {
                    landed = true;
                    break;
                }
            }
        }
        sb_arena_free(&arena);
    }
    sb_buf_free(&out);
    return landed;
}

static bool extract_cookies_headless(const char *browser_path, const char *profile_dir,
                                     sb_session_t *out, sb_err_t *err) {
    int to_chrome[2], from_chrome[2];
    if (pipe2(to_chrome, O_CLOEXEC) != 0) {
        sb_err_set(err, SB_ERR_CDP_ERROR, "pipe2 failed");
        return false;
    }
    if (pipe2(from_chrome, O_CLOEXEC) != 0) {
        close(to_chrome[0]);
        close(to_chrome[1]);
        sb_err_set(err, SB_ERR_CDP_ERROR, "pipe2 failed");
        return false;
    }

    char udd[SB_PATH_MAX + 32];
    snprintf(udd, sizeof(udd), "--user-data-dir=%s", profile_dir);

    pid_t pid = fork();
    if (pid < 0) {
        close(to_chrome[0]); close(to_chrome[1]);
        close(from_chrome[0]); close(from_chrome[1]);
        sb_err_set(err, SB_ERR_CDP_ERROR, "fork headless browser failed");
        return false;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        if (dup2(to_chrome[0], 3) < 0 || dup2(from_chrome[1], 4) < 0) _exit(126);
        fcntl(3, F_SETFD, 0);
        fcntl(4, F_SETFD, 0);
        char *argv[] = {
            (char *)browser_path,
            "--headless=new",
            udd,
            "--remote-debugging-pipe",
            "--no-first-run",
            "--no-default-browser-check",
            "about:blank",
            NULL
        };
        execv(browser_path, argv);
        _exit(127);
    }

    close(to_chrome[0]);
    close(from_chrome[1]);

    static const char req[] = "{\"id\":1,\"method\":\"Storage.getCookies\",\"params\":{}}";
    size_t rlen = sizeof(req); /* includes trailing NUL byte! */
    ssize_t wn = write(to_chrome[1], req, rlen);
    (void)wn;

    sb_buf_t frame;
    sb_buf_init(&frame);
    uint64_t deadline = sb_monotonic_ms() + 8000ULL;
    bool got_cookies = false;
    char rbuf[4096];

    while (sb_monotonic_ms() < deadline) {
        int wait_ms = (int)(deadline - sb_monotonic_ms());
        if (wait_ms < 1) wait_ms = 1;
        struct pollfd pfd = { .fd = from_chrome[0], .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1, wait_ms);
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) break;

        ssize_t n = read(from_chrome[0], rbuf, sizeof(rbuf));
        if (n <= 0) break;

        size_t pos = 0;
        while (pos < (size_t)n) {
            char *nul = memchr(rbuf + pos, '\0', (size_t)n - pos);
            if (!nul) {
                sb_buf_append(&frame, rbuf + pos, (size_t)n - pos);
                break;
            }
            size_t chunk = (size_t)(nul - (rbuf + pos));
            sb_buf_append(&frame, rbuf + pos, chunk);
            pos += chunk + 1;

            if (frame.len > 0) {
                sb_arena_t arena;
                sb_arena_init(&arena, 16384);
                sb_json_t *msg = sb_json_parse(&arena, frame.data, frame.len, NULL, 0);
                int64_t id = 0;
                if (msg && sb_json_as_i64(sb_json_obj_get(msg, "id"), &id) && id == 1) {
                    const sb_json_t *jerr = sb_json_obj_get(msg, "error");
                    if (jerr) {
                        sb_err_set(err, SB_ERR_CDP_ERROR, "%s",
                                   sb_json_str(sb_json_obj_get(jerr, "message"), "cdp error"));
                        sb_arena_free(&arena);
                        goto done;
                    }
                    const sb_json_t *cookies = sb_json_ptr(msg, "/result/cookies");
                    if (cookies && cookies->type == SB_JSON_ARR) {
                        for (size_t i = 0; i < cookies->u.arr.len; i++) {
                            const sb_json_t *c = cookies->u.arr.items[i];
                            const char *dom = sb_json_str(sb_json_obj_get(c, "domain"), "");
                            const char *name = sb_json_str(sb_json_obj_get(c, "name"), "");
                            const char *val = sb_json_str(sb_json_obj_get(c, "value"), "");
                            if (!*name) continue;
                            if (!strstr(dom, "youtube.com") && !strstr(dom, "google.com")) continue;
                            sb_session_add_cookie(out, name, val, dom);
                        }
                    }
                    got_cookies = true;
                    sb_arena_free(&arena);
                    goto done;
                }
                sb_arena_free(&arena);
            }
            sb_buf_clear(&frame);
        }
    }

    sb_err_set(err, SB_ERR_TIMEOUT, "CDP timeout on Storage.getCookies");

done:
    sb_buf_free(&frame);
    close(to_chrome[1]);
    close(from_chrome[0]);
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, NULL, 0);
    return got_cookies;
}

bool sb_auth_run_oauth_login(const char *browser_path, const char *temp_profile_dir,
                             atomic_bool *cancel_flag, uint64_t max_wait_ms,
                             sb_session_t *out_session, sb_err_t *err) {
    sb_session_init(out_session);
    if (!browser_path || !*browser_path || !temp_profile_dir || !*temp_profile_dir) {
        sb_err_set(err, SB_ERR_BROWSER_MISSING, "browser path missing");
        return false;
    }

    (void)sb_remove_tree(temp_profile_dir);
    if (!sb_mkdir_p(temp_profile_dir, 0700)) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to create temp browser profile");
        return false;
    }

    char udd[SB_PATH_MAX + 32];
    char app[512];
    snprintf(udd, sizeof(udd), "--user-data-dir=%s", temp_profile_dir);
    snprintf(app, sizeof(app), "--app=%s", GOOGLE_SIGNIN_URL);

    SB_INFO("auth", "launching OAuth-like login popup via %s", browser_path);
    pid_t pid = fork();
    if (pid < 0) {
        (void)sb_remove_tree(temp_profile_dir);
        sb_err_set(err, SB_ERR_INTERNAL, "fork login popup failed");
        return false;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *argv[] = {
            (char *)browser_path,
            udd,
            app,
            "--window-size=480,680",
            "--no-first-run",
            "--no-default-browser-check",
            "--disable-sync",
            "--disable-extensions",
            NULL
        };
        execv(browser_path, argv);
        _exit(127);
    }

    uint64_t deadline = sb_monotonic_ms() + (max_wait_ms > 0 ? max_wait_ms : 600000ULL);
    bool auto_detected = false;
    bool cancelled = false;
    bool timed_out = false;

    for (;;) {
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) {
            SB_DEBUG("auth", "login popup closed by user");
            pid = -1;
            break;
        }
        if (cancel_flag && atomic_load(cancel_flag)) {
            cancelled = true;
            terminate_pid(pid);
            pid = -1;
            break;
        }
        if (sb_monotonic_ms() >= deadline) {
            timed_out = true;
            terminate_pid(pid);
            pid = -1;
            break;
        }
        if (popup_landed_on_ytm(pid) || has_youtube_sapisid_in_profile(temp_profile_dir)) {
            SB_INFO("auth", "detected Google sign-in completion - auto-closing login popup");
            auto_detected = true;
            usleep(2200000);
            terminate_pid(pid);
            pid = -1;
            break;
        }
        usleep(400000);
    }

    if (cancelled) {
        (void)sb_remove_tree(temp_profile_dir);
        sb_err_set(err, SB_ERR_NOT_SIGNED_IN, "sign-in cancelled");
        return false;
    }
    if (timed_out) {
        (void)sb_remove_tree(temp_profile_dir);
        sb_err_set(err, SB_ERR_TIMEOUT, "sign-in timed out");
        return false;
    }

    bool ok = extract_cookies_headless(browser_path, temp_profile_dir, out_session, err);
    (void)sb_remove_tree(temp_profile_dir);
    if (!ok) {
        sb_session_free(out_session);
        return false;
    }
    if (!find_sapisid(out_session)) {
        sb_session_free(out_session);
        sb_err_set(err, SB_ERR_NOT_SIGNED_IN, "%s",
                   auto_detected ? "sign-in cookies were not persisted; please try again"
                                 : "sign-in window closed before signing in");
        return false;
    }
    return true;
}
