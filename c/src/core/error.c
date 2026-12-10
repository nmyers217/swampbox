#include "core/error.h"

#include <stdarg.h>
#include <stdio.h>

const char *sb_err_code_str(sb_err_code_t code) {
    switch (code) {
        case SB_OK:                  return "ok";
        case SB_ERR_BAD_ARGS:        return "bad-args";
        case SB_ERR_UNKNOWN_OP:      return "unknown-op";
        case SB_ERR_ENGINE_STOPPED:  return "engine-stopped";
        case SB_ERR_ENGINE_BUSY:     return "engine-busy";
        case SB_ERR_BROWSER_MISSING: return "browser-missing";
        case SB_ERR_CDP_ERROR:       return "cdp-error";
        case SB_ERR_PAGE_ERROR:      return "page-error";
        case SB_ERR_TIMEOUT:         return "timeout";
        case SB_ERR_NOT_SIGNED_IN:   return "not-signed-in";
        case SB_ERR_ART_FORBIDDEN:   return "art-forbidden";
        case SB_ERR_ART_FAILED:      return "art-failed";
        case SB_ERR_AUDIO_FAILED:    return "audio-failed";
        case SB_ERR_INTERNAL:        return "internal";
    }
    return "internal";
}

void sb_err_clear(sb_err_t *err) {
    if (!err) return;
    err->code = SB_OK;
    err->message[0] = '\0';
}

void sb_err_set(sb_err_t *err, sb_err_code_t code, const char *fmt, ...) {
    if (!err) return;
    err->code = code;
    if (!fmt) {
        err->message[0] = '\0';
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err->message, sizeof(err->message), fmt, ap);
    va_end(ap);
}
