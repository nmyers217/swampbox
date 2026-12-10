#include "ytm/innertube.h"

#include "core/log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WEB_REMIX_VERSION     "1.20250401.01.00"
#define ANDROID_MUSIC_VERSION "7.29.52"

void sb_innertube_init(sb_innertube_t *it, sb_http_t *http, sb_auth_t *auth) {
    memset(it, 0, sizeof(*it));
    it->http = http;
    it->auth = auth;
    snprintf(it->origin, sizeof(it->origin), "%s", SB_YTM_ORIGIN);
}

void sb_innertube_set_origin(sb_innertube_t *it, const char *origin) {
    if (!it || !origin || !*origin) return;
    snprintf(it->origin, sizeof(it->origin), "%s", origin);
    size_t n = strlen(it->origin);
    while (n > 0 && it->origin[n - 1] == '/') it->origin[--n] = '\0';
}

static bool build_innertube_payload(const char *body_json_obj, bool mobile,
                                    const char *visitor, sb_buf_t *out) {
    sb_buf_clear(out);
    sb_jw_t jw;
    sb_jw_init(&jw, out, false);
    sb_jw_obj_begin(&jw);

    /* Copy caller's top-level keys (if any) from body_json_obj. */
    if (body_json_obj && *body_json_obj) {
        sb_arena_t tmp;
        sb_arena_init(&tmp, 4096);
        sb_json_t *parsed = sb_json_parse(&tmp, body_json_obj, strlen(body_json_obj), NULL, 0);
        if (parsed && parsed->type == SB_JSON_OBJ) {
            for (size_t i = 0; i < parsed->u.obj.len; i++) {
                const sb_json_kv_t *kv = &parsed->u.obj.entries[i];
                if (kv->key_len == 7 && memcmp(kv->key, "context", 7) == 0) continue;
                sb_jw_keyn(&jw, kv->key, kv->key_len);
                sb_jw_value(&jw, kv->val);
            }
        }
        sb_arena_free(&tmp);
    }

    sb_jw_key(&jw, "context");
    sb_jw_obj_begin(&jw);
    sb_jw_key(&jw, "client");
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "clientName", mobile ? "ANDROID_MUSIC" : "WEB_REMIX");
    sb_jw_kv_str(&jw, "clientVersion", mobile ? ANDROID_MUSIC_VERSION : WEB_REMIX_VERSION);
    sb_jw_kv_str(&jw, "hl", "en");
    sb_jw_kv_str(&jw, "gl", "US");
    if (!mobile && visitor && *visitor) {
        sb_jw_kv_str(&jw, "visitorData", visitor);
    }
    sb_jw_obj_end(&jw);
    sb_jw_key(&jw, "user");
    sb_jw_obj_begin(&jw);
    sb_jw_obj_end(&jw);
    sb_jw_obj_end(&jw);

    sb_jw_obj_end(&jw);
    return !jw.failed;
}

static bool innertube_call_inner(sb_innertube_t *it, const char *endpoint,
                                 const char *body_json_obj, bool mobile,
                                 uint32_t timeout_secs, sb_arena_t *out_arena,
                                 sb_json_t **out_json, sb_err_t *err) {
    if (!it || !it->http || !endpoint || !out_arena || !out_json) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "invalid innertube args");
        return false;
    }
    *out_json = NULL;

    char *visitor = (!mobile && it->auth) ? sb_auth_get_visitor_data(it->auth) : NULL;

    sb_buf_t payload;
    sb_buf_init(&payload);
    if (!build_innertube_payload(body_json_obj, mobile, visitor, &payload)) {
        free(visitor);
        sb_buf_free(&payload);
        sb_err_set(err, SB_ERR_PAGE_ERROR, "failed to serialize InnerTube %s body", endpoint);
        return false;
    }

    char url[512];
    snprintf(url, sizeof(url), "%s/youtubei/v1/%s?prettyPrint=false", it->origin, endpoint);

    sb_hdr_builder_t hb;
    sb_hdr_builder_init(&hb);
    sb_hdr_builder_add(&hb, "Content-Type", "application/json");
    if (!mobile) {
        if (it->auth) sb_auth_apply_ytm_headers(it->auth, &hb, true);
        sb_hdr_builder_add(&hb, "X-Origin", SB_YTM_ORIGIN);
        sb_hdr_builder_add(&hb, "X-Youtube-Client-Name", "67");
        sb_hdr_builder_add(&hb, "X-Youtube-Client-Version", WEB_REMIX_VERSION);
        if (visitor && *visitor) {
            sb_hdr_builder_add(&hb, "X-Goog-Visitor-Id", visitor);
        }
    }
    free(visitor);

    sb_http_req_t req = {
        .method = "POST",
        .url = url,
        .headers = hb.items,
        .header_count = hb.count,
        .body = payload.data,
        .body_len = payload.len,
        .timeout_ms = (timeout_secs > 0 ? timeout_secs : 20U) * 1000U,
        .accept_gzip = true,
    };

    sb_http_resp_t resp;
    bool ok = sb_http_send(it->http, &req, &resp);
    sb_hdr_builder_free(&hb);
    sb_buf_free(&payload);

    if (!ok) {
        if (resp.timeout) {
            sb_err_set(err, SB_ERR_TIMEOUT, "InnerTube %s timed out", endpoint);
        } else {
            sb_err_set(err, SB_ERR_PAGE_ERROR, "InnerTube %s: %s", endpoint, resp.error);
        }
        sb_http_resp_free(&resp);
        return false;
    }

    if (!mobile && it->auth) {
        sb_auth_merge_set_cookies(it->auth, ".youtube.com", &resp);
    }

    if (!sb_http_resp_is_success(&resp)) {
        SB_DEBUG("innertube", "InnerTube %s returned HTTP %u", endpoint, (unsigned)resp.status);
        sb_err_set(err, SB_ERR_PAGE_ERROR, "InnerTube HTTP %u", (unsigned)resp.status);
        sb_http_resp_free(&resp);
        return false;
    }

    char jerr[128] = { 0 };
    sb_json_t *parsed = sb_json_parse(out_arena, resp.body.data ? resp.body.data : "",
                                      resp.body.len, jerr, sizeof(jerr));
    sb_http_resp_free(&resp);
    if (!parsed) {
        sb_err_set(err, SB_ERR_PAGE_ERROR, "InnerTube %s json: %s", endpoint, jerr);
        return false;
    }

    if (!mobile && it->auth) {
        const char *vd = NULL;
        if (sb_json_as_str(sb_json_ptr(parsed, "/responseContext/visitorData"), &vd, NULL) &&
            vd && *vd) {
            sb_auth_set_visitor_data(it->auth, vd);
        }
    }

    *out_json = parsed;
    return true;
}

bool sb_innertube_call(sb_innertube_t *it, const char *endpoint, const char *body_json_obj,
                       uint32_t timeout_secs, sb_arena_t *out_arena, sb_json_t **out_json,
                       sb_err_t *err) {
    return innertube_call_inner(it, endpoint, body_json_obj, false, timeout_secs,
                                out_arena, out_json, err);
}

bool sb_innertube_call_mobile(sb_innertube_t *it, const char *endpoint, const char *body_json_obj,
                              uint32_t timeout_secs, sb_arena_t *out_arena, sb_json_t **out_json,
                              sb_err_t *err) {
    return innertube_call_inner(it, endpoint, body_json_obj, true, timeout_secs,
                                out_arena, out_json, err);
}

bool sb_innertube_get_account_switcher(sb_innertube_t *it, uint32_t timeout_secs,
                                       sb_arena_t *out_arena, sb_json_t **out_json,
                                       sb_err_t *err) {
    if (!it || !it->http || !out_arena || !out_json) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "invalid args");
        return false;
    }
    *out_json = NULL;

    char url[512];
    snprintf(url, sizeof(url), "%s/getAccountSwitcherEndpoint", it->origin);

    sb_hdr_builder_t hb;
    sb_hdr_builder_init(&hb);
    if (it->auth) sb_auth_apply_ytm_headers(it->auth, &hb, false);

    sb_http_req_t req = {
        .method = "GET",
        .url = url,
        .headers = hb.items,
        .header_count = hb.count,
        .timeout_ms = (timeout_secs > 0 ? timeout_secs : 20U) * 1000U,
        .accept_gzip = true,
    };

    sb_http_resp_t resp;
    bool ok = sb_http_send(it->http, &req, &resp);
    sb_hdr_builder_free(&hb);
    if (!ok) {
        sb_err_set(err, SB_ERR_PAGE_ERROR, "getAccountSwitcherEndpoint: %s", resp.error);
        sb_http_resp_free(&resp);
        return false;
    }
    if (!sb_http_resp_is_success(&resp)) {
        sb_err_set(err, SB_ERR_PAGE_ERROR, "getAccountSwitcherEndpoint HTTP %u",
                   (unsigned)resp.status);
        sb_http_resp_free(&resp);
        return false;
    }

    const char *raw = resp.body.data ? resp.body.data : "";
    size_t rlen = resp.body.len;
    if (rlen >= 4 && memcmp(raw, ")]}'", 4) == 0) {
        raw += 4;
        rlen -= 4;
        while (rlen > 0 && isspace((unsigned char)*raw)) {
            raw++;
            rlen--;
        }
    }

    char jerr[128] = { 0 };
    sb_json_t *parsed = sb_json_parse(out_arena, raw, rlen, jerr, sizeof(jerr));
    sb_http_resp_free(&resp);
    if (!parsed) {
        sb_err_set(err, SB_ERR_PAGE_ERROR, "getAccountSwitcherEndpoint json: %s", jerr);
        return false;
    }
    *out_json = parsed;
    return true;
}
