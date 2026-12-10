#include "desktop/hypr.h"
#include "core/buf.h"
#include "core/config.h"
#include "core/log.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

struct sb_hypr_watcher {
    sb_loop_t *loop;
    char override_sock[SB_PATH_MAX];
    sb_hypr_reload_cb cb;
    void *ud;
    int fd;
    uint64_t retry_timer;
    sb_buf_t rx;
};

static bool find_hypr_socket2(char *out, size_t out_cap) {
    char runtime[SB_PATH_MAX];
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        snprintf(runtime, sizeof(runtime), "%s", xdg);
    } else {
        snprintf(runtime, sizeof(runtime), "/run/user/%u", (unsigned)getuid());
    }

    char hypr_dir[SB_PATH_MAX];
    int hn = snprintf(hypr_dir, sizeof(hypr_dir), "%s/hypr", runtime);
    if (hn <= 0 || (size_t)hn >= sizeof(hypr_dir)) return false;

    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (sig && *sig) {
        char cand[SB_PATH_MAX];
        int cn = snprintf(cand, sizeof(cand), "%s/%s/.socket2.sock", hypr_dir, sig);
        struct stat st;
        if (cn > 0 && (size_t)cn < sizeof(cand) && stat(cand, &st) == 0) {
            snprintf(out, out_cap, "%s", cand);
            return true;
        }
    }

    DIR *d = opendir(hypr_dir);
    if (!d) return false;
    time_t best_mtime = 0;
    bool found = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char cand[SB_PATH_MAX];
        int cn = snprintf(cand, sizeof(cand), "%s/%s/.socket2.sock", hypr_dir, ent->d_name);
        if (cn <= 0 || (size_t)cn >= sizeof(cand)) continue;
        struct stat st;
        if (stat(cand, &st) == 0) {
            if (!found || st.st_mtime > best_mtime) {
                best_mtime = st.st_mtime;
                snprintf(out, out_cap, "%s", cand);
                found = true;
            }
        }
    }
    closedir(d);
    return found;
}

static void schedule_reconnect(sb_hypr_watcher_t *w, uint64_t delay_ms);
static void try_connect(sb_hypr_watcher_t *w);

static void close_conn(sb_hypr_watcher_t *w) {
    if (w->fd >= 0) {
        sb_loop_del_fd(w->loop, w->fd);
        close(w->fd);
        w->fd = -1;
    }
    sb_buf_clear(&w->rx);
}

static void on_hypr_readable(sb_loop_t *loop, int fd, uint32_t events, void *ud) {
    (void)loop;
    (void)events;
    sb_hypr_watcher_t *w = ud;
    char tmp[1024];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            if (w->rx.len + (size_t)n > 65536) {
                sb_buf_clear(&w->rx);
            }
            if (!sb_buf_append(&w->rx, tmp, (size_t)n)) {
                sb_buf_clear(&w->rx);
                break;
            }
            /* Process complete newline-delimited events. */
            while (w->rx.data && w->rx.len > 0) {
                char *nl = memchr(w->rx.data, '\n', w->rx.len);
                if (!nl) break;
                size_t line_len = (size_t)(nl - w->rx.data);
                if (line_len >= 16 && memcmp(w->rx.data, "configreloaded>>", 16) == 0) {
                    if (w->cb) w->cb(w->ud);
                }
                size_t rem = w->rx.len - (line_len + 1);
                if (rem > 0) {
                    memmove(w->rx.data, nl + 1, rem);
                }
                w->rx.len = rem;
                w->rx.data[rem] = '\0';
            }
        } else if (n == 0) {
            close_conn(w);
            schedule_reconnect(w, 2000);
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            if (errno == EINTR) continue;
            close_conn(w);
            schedule_reconnect(w, 2000);
            return;
        }
    }
}

static void on_retry_timer(sb_loop_t *loop, uint64_t timer_id, void *ud) {
    (void)loop;
    (void)timer_id;
    sb_hypr_watcher_t *w = ud;
    w->retry_timer = 0;
    try_connect(w);
}

static void schedule_reconnect(sb_hypr_watcher_t *w, uint64_t delay_ms) {
    if (w->retry_timer != 0) return;
    w->retry_timer = sb_loop_add_timer(w->loop, delay_ms, 0, on_retry_timer, w);
}

static void try_connect(sb_hypr_watcher_t *w) {
    char sock_path[SB_PATH_MAX];
    if (w->override_sock[0] != '\0') {
        snprintf(sock_path, sizeof(sock_path), "%s", w->override_sock);
    } else if (!find_hypr_socket2(sock_path, sizeof(sock_path))) {
        schedule_reconnect(w, 5000);
        return;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        schedule_reconnect(w, 2000);
        return;
    }

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(sa.sun_path)) {
        close(fd);
        schedule_reconnect(w, 5000);
        return;
    }
    memcpy(sa.sun_path, sock_path, strlen(sock_path) + 1);

    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 && errno != EINPROGRESS) {
        SB_DEBUG("hypr", "socket2 connect failed: %s", strerror(errno));
        close(fd);
        schedule_reconnect(w, 2000);
        return;
    }

    w->fd = fd;
    if (!sb_loop_add_fd(w->loop, fd, SB_EV_READ, on_hypr_readable, w)) {
        close(fd);
        w->fd = -1;
        schedule_reconnect(w, 2000);
    }
}

sb_hypr_watcher_t *sb_hypr_watcher_start(sb_loop_t *loop, const char *override_sock,
                                         sb_hypr_reload_cb cb, void *ud) {
    if (!loop) return NULL;
    sb_hypr_watcher_t *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->loop = loop;
    w->cb = cb;
    w->ud = ud;
    w->fd = -1;
    sb_buf_init(&w->rx);
    if (override_sock && *override_sock) {
        snprintf(w->override_sock, sizeof(w->override_sock), "%s", override_sock);
    }
    try_connect(w);
    return w;
}

void sb_hypr_watcher_free(sb_hypr_watcher_t *w) {
    if (!w) return;
    if (w->retry_timer != 0) {
        sb_loop_del_timer(w->loop, w->retry_timer);
        w->retry_timer = 0;
    }
    close_conn(w);
    sb_buf_free(&w->rx);
    free(w);
}
