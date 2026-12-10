#ifndef SB_CORE_ERROR_H
#define SB_CORE_ERROR_H

typedef enum {
    SB_OK = 0,
    SB_ERR_BAD_ARGS,
    SB_ERR_UNKNOWN_OP,
    SB_ERR_ENGINE_STOPPED,
    SB_ERR_ENGINE_BUSY,
    SB_ERR_BROWSER_MISSING,
    SB_ERR_CDP_ERROR,
    SB_ERR_PAGE_ERROR,
    SB_ERR_TIMEOUT,
    SB_ERR_NOT_SIGNED_IN,
    SB_ERR_ART_FORBIDDEN,
    SB_ERR_ART_FAILED,
    SB_ERR_AUDIO_FAILED,
    SB_ERR_INTERNAL
} sb_err_code_t;

typedef struct {
    sb_err_code_t code;
    char message[256];
} sb_err_t;

const char *sb_err_code_str(sb_err_code_t code);
void sb_err_clear(sb_err_t *err);
void sb_err_set(sb_err_t *err, sb_err_code_t code, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#endif /* SB_CORE_ERROR_H */
