#include <curl/curl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef size_t (*sb_write_cb)(const uint8_t *data, size_t len, void *userdata);
typedef size_t (*sb_header_cb)(const uint8_t *data, size_t len, void *userdata);
typedef int (*sb_cancel_cb)(void *userdata);

typedef struct sb_curl_multi {
    CURLM *curlm;
} sb_curl_multi_t;

typedef struct sb_curl_req {
    CURL *easy;
    struct curl_slist *hdrs;
    sb_write_cb write_cb;
    sb_header_cb header_cb;
    sb_cancel_cb cancel_cb;
    void *userdata;
    char errbuf[CURL_ERROR_SIZE];
} sb_curl_req_t;

static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;

static void init_curl_global(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

static size_t trampoline_write(char *ptr, size_t size, size_t nmemb, void *ud) {
    sb_curl_req_t *req = (sb_curl_req_t *)ud;
    size_t total = size * nmemb;
    if (!req->write_cb) return total;
    return req->write_cb((const uint8_t *)ptr, total, req->userdata);
}

static size_t trampoline_header(char *ptr, size_t size, size_t nmemb, void *ud) {
    sb_curl_req_t *req = (sb_curl_req_t *)ud;
    size_t total = size * nmemb;
    if (!req->header_cb) return total;
    return req->header_cb((const uint8_t *)ptr, total, req->userdata);
}

static int trampoline_xfer(
    void *ud,
    curl_off_t dltotal,
    curl_off_t dlnow,
    curl_off_t ultotal,
    curl_off_t ulnow
) {
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    sb_curl_req_t *req = (sb_curl_req_t *)ud;
    return (req->cancel_cb && req->cancel_cb(req->userdata)) ? 1 : 0;
}

sb_curl_multi_t *sb_curl_multi_new(void) {
    pthread_once(&g_curl_once, init_curl_global);
    sb_curl_multi_t *m = (sb_curl_multi_t *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->curlm = curl_multi_init();
    if (!m->curlm) {
        free(m);
        return NULL;
    }
    curl_multi_setopt(m->curlm, CURLMOPT_MAX_HOST_CONNECTIONS, 4L);
    curl_multi_setopt(m->curlm, CURLMOPT_MAXCONNECTS, 8L);
    return m;
}

void sb_curl_multi_free(sb_curl_multi_t *m) {
    if (!m) return;
    if (m->curlm) curl_multi_cleanup(m->curlm);
    free(m);
}

void sb_curl_multi_wakeup(sb_curl_multi_t *m) {
    if (m && m->curlm) curl_multi_wakeup(m->curlm);
}

sb_curl_req_t *sb_curl_multi_add(
    sb_curl_multi_t *m,
    const char *url,
    int is_post,
    const char *const *headers,
    size_t header_count,
    const uint8_t *body,
    size_t body_len,
    long timeout_ms,
    sb_write_cb write_cb,
    sb_header_cb header_cb,
    sb_cancel_cb cancel_cb,
    void *userdata
) {
    if (!m || !m->curlm || !url) return NULL;
    sb_curl_req_t *req = (sb_curl_req_t *)calloc(1, sizeof(*req));
    if (!req) return NULL;

    req->easy = curl_easy_init();
    if (!req->easy) {
        free(req);
        return NULL;
    }

    req->write_cb = write_cb;
    req->header_cb = header_cb;
    req->cancel_cb = cancel_cb;
    req->userdata = userdata;

    curl_easy_setopt(req->easy, CURLOPT_URL, url);
    curl_easy_setopt(req->easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(req->easy, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    if (timeout_ms > 0) {
        curl_easy_setopt(req->easy, CURLOPT_TIMEOUT_MS, timeout_ms);
    }
    curl_easy_setopt(req->easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(req->easy, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(req->easy, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(req->easy, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(req->easy, CURLOPT_TCP_KEEPIDLE, 15L);
    curl_easy_setopt(req->easy, CURLOPT_ERRORBUFFER, req->errbuf);
    curl_easy_setopt(req->easy, CURLOPT_PRIVATE, req);
    curl_easy_setopt(req->easy, CURLOPT_WRITEFUNCTION, trampoline_write);
    curl_easy_setopt(req->easy, CURLOPT_WRITEDATA, req);
    curl_easy_setopt(req->easy, CURLOPT_HEADERFUNCTION, trampoline_header);
    curl_easy_setopt(req->easy, CURLOPT_HEADERDATA, req);
    curl_easy_setopt(req->easy, CURLOPT_XFERINFOFUNCTION, trampoline_xfer);
    curl_easy_setopt(req->easy, CURLOPT_XFERINFODATA, req);
    curl_easy_setopt(req->easy, CURLOPT_NOPROGRESS, 0L);

    if (is_post) {
        curl_easy_setopt(req->easy, CURLOPT_POST, 1L);
        curl_easy_setopt(req->easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body_len);
        curl_easy_setopt(
            req->easy,
            CURLOPT_COPYPOSTFIELDS,
            (body && body_len > 0) ? (const char *)body : ""
        );
        req->hdrs = curl_slist_append(req->hdrs, "Expect:");
    }

    for (size_t i = 0; i < header_count; i++) {
        if (headers[i]) {
            req->hdrs = curl_slist_append(req->hdrs, headers[i]);
        }
    }
    if (req->hdrs) {
        curl_easy_setopt(req->easy, CURLOPT_HTTPHEADER, req->hdrs);
    }

    if (curl_multi_add_handle(m->curlm, req->easy) != CURLM_OK) {
        if (req->hdrs) curl_slist_free_all(req->hdrs);
        curl_easy_cleanup(req->easy);
        free(req);
        return NULL;
    }

    return req;
}

int sb_curl_multi_perform(sb_curl_multi_t *m) {
    if (!m || !m->curlm) return -1;
    int running = 0;
    CURLMcode mc = curl_multi_perform(m->curlm, &running);
    return (mc == CURLM_OK) ? running : -1;
}

int sb_curl_multi_poll(sb_curl_multi_t *m, int timeout_ms) {
    if (!m || !m->curlm) return -1;
    int numfds = 0;
    CURLMcode mc = curl_multi_poll(m->curlm, NULL, 0, timeout_ms, &numfds);
    return (mc == CURLM_OK) ? numfds : -1;
}

int sb_curl_multi_pop_done(
    sb_curl_multi_t *m,
    void **out_userdata,
    long *out_http_status,
    int *out_curl_code,
    int *out_is_timeout,
    char *err_buf,
    size_t err_buf_len
) {
    if (!m || !m->curlm) return 0;
    int msgs = 0;
    CURLMsg *msg = NULL;
    while ((msg = curl_multi_info_read(m->curlm, &msgs)) != NULL) {
        if (msg->msg != CURLMSG_DONE) continue;
        CURL *easy = msg->easy_handle;
        CURLcode res = msg->data.result;
        sb_curl_req_t *req = NULL;
        curl_easy_getinfo(easy, CURLINFO_PRIVATE, &req);

        long status = 0;
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);

        if (out_http_status) *out_http_status = status;
        if (out_curl_code) *out_curl_code = (int)res;
        if (out_is_timeout) *out_is_timeout = (res == CURLE_OPERATION_TIMEDOUT) ? 1 : 0;
        if (err_buf && err_buf_len > 0) {
            const char *src = (req && req->errbuf[0]) ? req->errbuf : curl_easy_strerror(res);
            snprintf(err_buf, err_buf_len, "%s", src ? src : "curl error");
        }
        if (out_userdata) *out_userdata = req ? req->userdata : NULL;

        curl_multi_remove_handle(m->curlm, easy);
        if (req) {
            if (req->hdrs) curl_slist_free_all(req->hdrs);
            free(req);
        }
        curl_easy_cleanup(easy);
        return 1;
    }
    return 0;
}
