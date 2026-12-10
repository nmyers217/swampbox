#include "core/loop.h"
#include "core/buf.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <unistd.h>

typedef struct {
    int fd;
    bool active;
    uint32_t events;
    sb_fd_cb cb;
    void *ud;
} fd_slot_t;

typedef struct {
    uint64_t id;
    uint64_t due_ms;
    uint64_t interval_ms;
    bool active;
    sb_timer_cb cb;
    void *ud;
} timer_slot_t;

struct sb_loop {
    int epfd;
    int wake_fd;
    int sig_fd;
    bool running;
    bool stopped;

    fd_slot_t *fds;
    size_t fd_cap;

    timer_slot_t *timers;
    size_t timer_len;
    size_t timer_cap;
    uint64_t next_timer_id;

    sb_wake_cb wake_cb;
    void *wake_ud;
};

static uint32_t to_epoll_mask(uint32_t ev) {
    uint32_t m = 0;
    if (ev & SB_EV_READ)  m |= EPOLLIN;
    if (ev & SB_EV_WRITE) m |= EPOLLOUT;
    return m;
}

static uint32_t from_epoll_mask(uint32_t ev) {
    uint32_t m = 0;
    if (ev & EPOLLIN)  m |= SB_EV_READ;
    if (ev & EPOLLOUT) m |= SB_EV_WRITE;
    if (ev & EPOLLERR) m |= SB_EV_ERR;
    if (ev & (EPOLLHUP | EPOLLRDHUP)) m |= SB_EV_HUP;
    return m;
}

sb_loop_t *sb_loop_new(bool catch_signals) {
    sb_loop_t *loop = calloc(1, sizeof(*loop));
    if (!loop) return NULL;
    loop->epfd = -1;
    loop->wake_fd = -1;
    loop->sig_fd = -1;
    loop->next_timer_id = 1;

    loop->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (loop->epfd < 0) goto fail;

    loop->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (loop->wake_fd < 0) goto fail;

    struct epoll_event ev = { .events = EPOLLIN, .data.fd = loop->wake_fd };
    if (epoll_ctl(loop->epfd, EPOLL_CTL_ADD, loop->wake_fd, &ev) != 0) goto fail;

    if (catch_signals) {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGTERM);
        sigaddset(&mask, SIGINT);
        if (pthread_sigmask(SIG_BLOCK, &mask, NULL) != 0) goto fail;
        loop->sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
        if (loop->sig_fd < 0) goto fail;
        ev.data.fd = loop->sig_fd;
        if (epoll_ctl(loop->epfd, EPOLL_CTL_ADD, loop->sig_fd, &ev) != 0) goto fail;
    }

    return loop;

fail:
    sb_loop_free(loop);
    return NULL;
}

void sb_loop_free(sb_loop_t *loop) {
    if (!loop) return;
    if (loop->sig_fd >= 0) close(loop->sig_fd);
    if (loop->wake_fd >= 0) close(loop->wake_fd);
    if (loop->epfd >= 0) close(loop->epfd);
    free(loop->fds);
    free(loop->timers);
    free(loop);
}

static bool ensure_fd_slot(sb_loop_t *loop, int fd) {
    if (fd < 0) return false;
    size_t idx = (size_t)fd;
    if (idx < loop->fd_cap) return true;
    size_t ncap = loop->fd_cap ? loop->fd_cap : 32;
    while (ncap <= idx) {
        ncap *= 2;
    }
    fd_slot_t *nf = realloc(loop->fds, ncap * sizeof(*nf));
    if (!nf) return false;
    memset(nf + loop->fd_cap, 0, (ncap - loop->fd_cap) * sizeof(*nf));
    loop->fds = nf;
    loop->fd_cap = ncap;
    return true;
}

bool sb_loop_add_fd(sb_loop_t *loop, int fd, uint32_t events, sb_fd_cb cb, void *ud) {
    if (!loop || fd < 0 || !cb) return false;
    if (!ensure_fd_slot(loop, fd)) return false;

    struct epoll_event ev = { .events = to_epoll_mask(events), .data.fd = fd };
    if (epoll_ctl(loop->epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
        return false;
    }
    fd_slot_t *s = &loop->fds[(size_t)fd];
    s->fd = fd;
    s->active = true;
    s->events = events;
    s->cb = cb;
    s->ud = ud;
    return true;
}

bool sb_loop_mod_fd(sb_loop_t *loop, int fd, uint32_t events) {
    if (!loop || fd < 0 || (size_t)fd >= loop->fd_cap) return false;
    fd_slot_t *s = &loop->fds[(size_t)fd];
    if (!s->active) return false;
    if (s->events == events) return true;
    struct epoll_event ev = { .events = to_epoll_mask(events), .data.fd = fd };
    if (epoll_ctl(loop->epfd, EPOLL_CTL_MOD, fd, &ev) != 0) {
        return false;
    }
    s->events = events;
    return true;
}

void sb_loop_del_fd(sb_loop_t *loop, int fd) {
    if (!loop || fd < 0 || (size_t)fd >= loop->fd_cap) return;
    fd_slot_t *s = &loop->fds[(size_t)fd];
    if (!s->active) return;
    (void)epoll_ctl(loop->epfd, EPOLL_CTL_DEL, fd, NULL);
    memset(s, 0, sizeof(*s));
}

uint64_t sb_loop_add_timer(sb_loop_t *loop, uint64_t delay_ms, uint64_t interval_ms,
                           sb_timer_cb cb, void *ud) {
    if (!loop || !cb) return 0;
    /* Reuse inactive slot if available. */
    timer_slot_t *slot = NULL;
    for (size_t i = 0; i < loop->timer_len; i++) {
        if (!loop->timers[i].active) {
            slot = &loop->timers[i];
            break;
        }
    }
    if (!slot) {
        if (loop->timer_len == loop->timer_cap) {
            size_t ncap = loop->timer_cap ? loop->timer_cap * 2 : 16;
            timer_slot_t *nt = realloc(loop->timers, ncap * sizeof(*nt));
            if (!nt) return 0;
            loop->timers = nt;
            loop->timer_cap = ncap;
        }
        slot = &loop->timers[loop->timer_len++];
    }
    uint64_t id = loop->next_timer_id++;
    slot->id = id;
    slot->due_ms = sb_monotonic_ms() + delay_ms;
    slot->interval_ms = interval_ms;
    slot->active = true;
    slot->cb = cb;
    slot->ud = ud;
    return id;
}

void sb_loop_del_timer(sb_loop_t *loop, uint64_t timer_id) {
    if (!loop || timer_id == 0) return;
    for (size_t i = 0; i < loop->timer_len; i++) {
        if (loop->timers[i].active && loop->timers[i].id == timer_id) {
            loop->timers[i].active = false;
            return;
        }
    }
}

void sb_loop_set_wakeup(sb_loop_t *loop, sb_wake_cb cb, void *ud) {
    if (!loop) return;
    loop->wake_cb = cb;
    loop->wake_ud = ud;
}

void sb_loop_wakeup(sb_loop_t *loop) {
    if (!loop || loop->wake_fd < 0) return;
    uint64_t one = 1;
    ssize_t w = write(loop->wake_fd, &one, sizeof(one));
    (void)w;
}

void sb_loop_stop(sb_loop_t *loop) {
    if (!loop) return;
    loop->stopped = true;
    sb_loop_wakeup(loop);
}

bool sb_loop_is_running(const sb_loop_t *loop) {
    return loop && loop->running && !loop->stopped;
}

static int next_timeout_ms(const sb_loop_t *loop) {
    uint64_t now = sb_monotonic_ms();
    bool has_any = false;
    uint64_t min_delta = 0;
    for (size_t i = 0; i < loop->timer_len; i++) {
        const timer_slot_t *t = &loop->timers[i];
        if (!t->active) continue;
        uint64_t delta = (t->due_ms > now) ? (t->due_ms - now) : 0;
        if (!has_any || delta < min_delta) {
            min_delta = delta;
            has_any = true;
        }
    }
    if (!has_any) return -1;
    if (min_delta > 60000ULL) return 60000;
    return (int)min_delta;
}

static void fire_due_timers(sb_loop_t *loop) {
    uint64_t now = sb_monotonic_ms();
    size_t count = loop->timer_len;
    for (size_t i = 0; i < count && !loop->stopped; i++) {
        if (i >= loop->timer_len) break;
        timer_slot_t *t = &loop->timers[i];
        if (!t->active || t->due_ms > now) continue;

        uint64_t id = t->id;
        sb_timer_cb cb = t->cb;
        void *ud = t->ud;
        if (t->interval_ms > 0) {
            t->due_ms = now + t->interval_ms;
        } else {
            t->active = false;
        }
        cb(loop, id, ud);
    }
}

int sb_loop_run(sb_loop_t *loop) {
    if (!loop) return -1;
    loop->running = true;
    loop->stopped = false;

    struct epoll_event evs[32];
    while (!loop->stopped) {
        int timeout = next_timeout_ms(loop);
        int n = epoll_wait(loop->epfd, evs, 32, timeout);
        if (n < 0) {
            if (errno == EINTR) continue;
            loop->running = false;
            return -1;
        }

        for (int i = 0; i < n && !loop->stopped; i++) {
            int fd = evs[i].data.fd;
            if (fd == loop->sig_fd) {
                struct signalfd_siginfo si;
                while (read(loop->sig_fd, &si, sizeof(si)) > 0) {}
                loop->stopped = true;
                break;
            }
            if (fd == loop->wake_fd) {
                uint64_t val = 0;
                while (read(loop->wake_fd, &val, sizeof(val)) > 0) {}
                if (loop->wake_cb && !loop->stopped) {
                    loop->wake_cb(loop, loop->wake_ud);
                }
                continue;
            }
            if (fd >= 0 && (size_t)fd < loop->fd_cap) {
                fd_slot_t s = loop->fds[(size_t)fd];
                if (s.active && s.cb) {
                    s.cb(loop, fd, from_epoll_mask(evs[i].events), s.ud);
                }
            }
        }

        if (!loop->stopped) {
            fire_due_timers(loop);
        }
    }

    loop->running = false;
    return 0;
}
