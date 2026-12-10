#include "core/log.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static sb_log_level_t g_log_level = SB_LOG_INFO;

static int str_contains_ci(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) return 1;
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

void sb_log_init(void) {
    const char *env = getenv("SWAMPBOX_LOG");
    if (!env || !*env) {
        env = getenv("RUST_LOG");
    }
    if (!env || !*env) {
        g_log_level = SB_LOG_INFO;
        return;
    }
    if (str_contains_ci(env, "trace")) {
        g_log_level = SB_LOG_TRACE;
    } else if (str_contains_ci(env, "debug")) {
        g_log_level = SB_LOG_DEBUG;
    } else if (str_contains_ci(env, "warn")) {
        g_log_level = SB_LOG_WARN;
    } else if (str_contains_ci(env, "error")) {
        g_log_level = SB_LOG_ERROR;
    } else {
        g_log_level = SB_LOG_INFO;
    }
}

void sb_log_set_level(sb_log_level_t lvl) {
    g_log_level = lvl;
}

sb_log_level_t sb_log_get_level(void) {
    return g_log_level;
}

void sb_log_msg(sb_log_level_t lvl, const char *target, const char *fmt, ...) {
    if (lvl > g_log_level) {
        return;
    }
    static const char *const names[] = { "ERROR", "WARN", "INFO", "DEBUG", "TRACE" };
    const char *tag = (lvl >= 0 && lvl <= SB_LOG_TRACE) ? names[lvl] : "INFO";
    fprintf(stderr, "%s %s: ", tag, target ? target : "swampbox");
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
