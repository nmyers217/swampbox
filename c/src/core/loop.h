#ifndef SB_CORE_LOOP_H
#define SB_CORE_LOOP_H

#include <stdbool.h>
#include <stdint.h>

typedef struct sb_loop sb_loop_t;

typedef void (*sb_fd_cb)(sb_loop_t *loop, int fd, uint32_t events, void *ud);
typedef void (*sb_timer_cb)(sb_loop_t *loop, uint64_t timer_id, void *ud);
typedef void (*sb_wake_cb)(sb_loop_t *loop, void *ud);

/* Event mask flags (mirrors EPOLLIN / EPOLLOUT / EPOLLERR / EPOLLHUP). */
#define SB_EV_READ  0x001U
#define SB_EV_WRITE 0x004U
#define SB_EV_ERR   0x008U
#define SB_EV_HUP   0x010U

sb_loop_t *sb_loop_new(bool catch_signals);
void sb_loop_free(sb_loop_t *loop);

bool sb_loop_add_fd(sb_loop_t *loop, int fd, uint32_t events, sb_fd_cb cb, void *ud);
bool sb_loop_mod_fd(sb_loop_t *loop, int fd, uint32_t events);
void sb_loop_del_fd(sb_loop_t *loop, int fd);

/* Schedule one-shot (interval_ms == 0) or repeating timer. Returns id > 0 on success. */
uint64_t sb_loop_add_timer(sb_loop_t *loop, uint64_t delay_ms, uint64_t interval_ms,
                           sb_timer_cb cb, void *ud);
void sb_loop_del_timer(sb_loop_t *loop, uint64_t timer_id);

/* Cross-thread wakeup callback. Safe to call sb_loop_wakeup() from any thread. */
void sb_loop_set_wakeup(sb_loop_t *loop, sb_wake_cb cb, void *ud);
void sb_loop_wakeup(sb_loop_t *loop);

void sb_loop_stop(sb_loop_t *loop);
bool sb_loop_is_running(const sb_loop_t *loop);
int sb_loop_run(sb_loop_t *loop);

#endif /* SB_CORE_LOOP_H */
