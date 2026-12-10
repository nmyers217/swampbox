#ifndef SB_CORE_LOG_H
#define SB_CORE_LOG_H

typedef enum {
    SB_LOG_ERROR = 0,
    SB_LOG_WARN  = 1,
    SB_LOG_INFO  = 2,
    SB_LOG_DEBUG = 3,
    SB_LOG_TRACE = 4
} sb_log_level_t;

void sb_log_init(void);
void sb_log_set_level(sb_log_level_t lvl);
sb_log_level_t sb_log_get_level(void);
void sb_log_msg(sb_log_level_t lvl, const char *target, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#define SB_ERR(tgt, ...)   sb_log_msg(SB_LOG_ERROR, tgt, __VA_ARGS__)
#define SB_WARN(tgt, ...)  sb_log_msg(SB_LOG_WARN,  tgt, __VA_ARGS__)
#define SB_INFO(tgt, ...)  sb_log_msg(SB_LOG_INFO,  tgt, __VA_ARGS__)
#define SB_DEBUG(tgt, ...) sb_log_msg(SB_LOG_DEBUG, tgt, __VA_ARGS__)
#define SB_TRACE(tgt, ...) sb_log_msg(SB_LOG_TRACE, tgt, __VA_ARGS__)

#endif /* SB_CORE_LOG_H */
