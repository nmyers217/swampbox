#include "app/server.h"
#include "core/log.h"
#include "desktop/hypr.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define SB_CLIENT_MAX_TX_BYTES (256U * 1024U)

typedef struct sb_client {
    struct sb_client *next;
    sb_server_t *srv;
    uint64_t client_id;
    int fd;
    bool viz_subscribed;
    bool discarding_line;
    sb_buf_t rx;
    sb_buf_t tx;
    size_t tx_off;
} sb_client_t;

struct sb_server {
    sb_loop_t *loop;
    char socket_path[SB_PATH_MAX];
    int lock_fd;
    int listen_fd;
    sb_server_opts_t opts;
    sb_client_t *clients;
    uint64_t next_client_id;
    size_t client_count;
    size_t viz_count;
    sb_hypr_watcher_t *hypr;
};

static void client_close(sb_client_t *c) {
    sb_server_t *srv = c->srv;
    if (c->viz_subscribed) {
        c->viz_subscribed = false;
        if (srv->viz_count > 0) srv->viz_count--;
        if (srv->opts.on_viz_change) {
            srv->opts.on_viz_change(srv->viz_count, srv->opts.ud);
        }
    }
    sb_loop_del_fd(srv->loop, c->fd);
    close(c->fd);

    sb_client_t **pp = &srv->clients;
    while (*pp) {
        if (*pp == c) {
            *pp = c->next;
            if (srv->client_count > 0) srv->client_count--;
            break;
        }
        pp = &(*pp)->next;
    }

    sb_buf_free(&c->rx);
    sb_buf_free(&c->tx);
    free(c);
}

static sb_client_t *find_client(sb_server_t *srv, uint64_t client_id) {
    if (!srv || client_id == 0) return NULL;
    for (sb_client_t *c = srv->clients; c; c = c->next) {
        if (c->client_id == client_id) return c;
    }
    return NULL;
}

static bool client_flush_tx(sb_client_t *c) {
    while (c->tx_off < c->tx.len) {
        ssize_t w = send(c->fd, c->tx.data + c->tx_off, c->tx.len - c->tx_off, MSG_NOSIGNAL);
        if (w > 0) {
            c->tx_off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            (void)sb_loop_mod_fd(c->srv->loop, c->fd, SB_EV_READ | SB_EV_WRITE);
            return true;
        } else {
            return false;
        }
    }
    c->tx.len = 0;
    c->tx_off = 0;
    if (c->tx.data) c->tx.data[0] = '\0';
    (void)sb_loop_mod_fd(c->srv->loop, c->fd, SB_EV_READ);
    return true;
}

static bool client_queue_line(sb_client_t *c, const char *line, size_t len, bool is_event) {
    size_t pending = c->tx.len - c->tx_off;
    if (is_event && pending + len + 1 > SB_CLIENT_MAX_TX_BYTES) {
        SB_DEBUG("server", "dropping slow event subscriber");
        return false;
    }
    if (c->tx_off > 0 && c->tx_off == c->tx.len) {
        c->tx.len = 0;
        c->tx_off = 0;
    } else if (c->tx_off > 4096) {
        size_t rem = c->tx.len - c->tx_off;
        memmove(c->tx.data, c->tx.data + c->tx_off, rem);
        c->tx.len = rem;
        c->tx_off = 0;
    }
    if (!sb_buf_append(&c->tx, line, len) || !sb_buf_append_ch(&c->tx, '\n')) {
        return false;
    }
    return client_flush_tx(c);
}

static void send_rpc_err(sb_client_t *c, uint64_t id, const sb_err_t *err) {
    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_u64(&jw, "id", id);
    sb_jw_kv_bool(&jw, "ok", false);
    sb_jw_kv_str(&jw, "error", sb_err_code_str(err ? err->code : SB_ERR_INTERNAL));
    sb_jw_kv_str(&jw, "message", (err && err->message[0]) ? err->message : "internal error");
    sb_jw_obj_end(&jw);
    if (out.data) {
        if (!client_queue_line(c, out.data, out.len, false)) {
            client_close(c);
        }
    }
    sb_buf_free(&out);
}

static void send_rpc_ok(sb_client_t *c, uint64_t id, const char *data_json, size_t data_len) {
    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_u64(&jw, "id", id);
    sb_jw_kv_bool(&jw, "ok", true);
    sb_jw_key(&jw, "data");
    if (data_json && data_len > 0) {
        sb_jw_raw(&jw, data_json, data_len);
    } else {
        sb_jw_obj_begin(&jw);
        sb_jw_obj_end(&jw);
    }
    sb_jw_obj_end(&jw);
    if (out.data) {
        if (!client_queue_line(c, out.data, out.len, false)) {
            client_close(c);
        }
    }
    sb_buf_free(&out);
}

void sb_server_reply_ok(sb_server_t *srv, uint64_t client_id, uint64_t req_id,
                        const char *data_json, size_t data_len) {
    sb_client_t *c = find_client(srv, client_id);
    if (!c) return;
    send_rpc_ok(c, req_id, data_json, data_len);
}

void sb_server_reply_err(sb_server_t *srv, uint64_t client_id, uint64_t req_id,
                         const sb_err_t *err) {
    sb_client_t *c = find_client(srv, client_id);
    if (!c) return;
    send_rpc_err(c, req_id, err);
}

static bool handle_rpc_line(sb_client_t *c, const char *line, size_t len) {
    while (len > 0 && (line[0] == ' ' || line[0] == '\t' || line[0] == '\r')) {
        line++;
        len--;
    }
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t' || line[len - 1] == '\r')) {
        len--;
    }
    if (len == 0) return true;

    uint64_t cid = c->client_id;
    sb_server_t *srv = c->srv;

    sb_arena_t arena;
    sb_arena_init(&arena, 4096);
    char parse_err[128];
    sb_json_t *req = sb_json_parse(&arena, line, len, parse_err, sizeof(parse_err));
    if (!req || req->type != SB_JSON_OBJ) {
        sb_err_t err;
        sb_err_set(&err, SB_ERR_BAD_ARGS, "invalid json: %s",
                   parse_err[0] ? parse_err : "expected object");
        send_rpc_err(c, 0, &err);
        sb_arena_free(&arena);
        return find_client(srv, cid) != NULL;
    }

    uint64_t id = 0;
    const sb_json_t *id_v = sb_json_obj_get(req, "id");
    const sb_json_t *op_v = sb_json_obj_get(req, "op");
    const char *op = NULL;
    if (!sb_json_as_u64(id_v, &id) || !sb_json_as_str(op_v, &op, NULL) || !op || !*op) {
        sb_err_t err;
        sb_err_set(&err, SB_ERR_BAD_ARGS, "missing required 'id' or 'op' field");
        send_rpc_err(c, id, &err);
        sb_arena_free(&arena);
        return find_client(srv, cid) != NULL;
    }

    const sb_json_t *args = sb_json_obj_get(req, "args");
    if (args && args->type != SB_JSON_NULL && args->type != SB_JSON_OBJ) {
        sb_err_t err;
        sb_err_set(&err, SB_ERR_BAD_ARGS, "args must be a JSON object");
        send_rpc_err(c, id, &err);
        sb_arena_free(&arena);
        return find_client(srv, cid) != NULL;
    }

    if (strcmp(op, "bridge.quit") == 0) {
        static const char quit_json[] = "{\"quitting\":true}";
        send_rpc_ok(c, id, quit_json, sizeof(quit_json) - 1);
        SB_INFO("server", "bridge.quit requested — shutting down");
        sb_loop_stop(srv->loop);
        sb_arena_free(&arena);
        return false;
    }

    if (strcmp(op, "visualizer.subscribe") == 0) {
        bool enabled = true;
        const sb_json_t *en_v = args ? sb_json_obj_get(args, "enabled") : NULL;
        if (en_v && en_v->type != SB_JSON_NULL) {
            if (!sb_json_as_bool(en_v, &enabled)) {
                sb_err_t err;
                sb_err_set(&err, SB_ERR_BAD_ARGS, "enabled must be a boolean");
                send_rpc_err(c, id, &err);
                sb_arena_free(&arena);
                return find_client(srv, cid) != NULL;
            }
        }
        bool prev = c->viz_subscribed;
        c->viz_subscribed = enabled;
        if (enabled && !prev) {
            srv->viz_count++;
            if (srv->opts.on_viz_change) {
                srv->opts.on_viz_change(srv->viz_count, srv->opts.ud);
            }
        } else if (!enabled && prev) {
            if (srv->viz_count > 0) srv->viz_count--;
            if (srv->opts.on_viz_change) {
                srv->opts.on_viz_change(srv->viz_count, srv->opts.ud);
            }
        }
        char data[48];
        int dn = snprintf(data, sizeof(data), "{\"subscribed\":%s}", enabled ? "true" : "false");
        send_rpc_ok(c, id, data, dn > 0 ? (size_t)dn : 0);
        sb_arena_free(&arena);
        return find_client(srv, cid) != NULL;
    }

    sb_err_t err;
    sb_err_clear(&err);
    sb_buf_t data_out;
    sb_buf_init(&data_out);
    int rc = SB_RPC_ERR;

    if (srv->opts.on_rpc_async) {
        rc = srv->opts.on_rpc_async(srv, cid, id, op, args, &data_out, &err, srv->opts.ud);
    } else if (srv->opts.on_rpc) {
        rc = srv->opts.on_rpc(op, args, &data_out, &err, srv->opts.ud) ? SB_RPC_OK : SB_RPC_ERR;
    } else {
        sb_err_set(&err, SB_ERR_UNKNOWN_OP, "unknown op: %s", op);
    }

    if (rc == SB_RPC_OK) {
        if (find_client(srv, cid)) {
            send_rpc_ok(c, id, data_out.data, data_out.len);
        }
    } else if (rc == SB_RPC_ERR) {
        if (err.code == SB_OK) {
            sb_err_set(&err, SB_ERR_INTERNAL, "op failed");
        }
        if (find_client(srv, cid)) {
            send_rpc_err(c, id, &err);
        }
    }
    /* SB_RPC_DEFERRED: reply will arrive asynchronously via sb_server_reply_ok/err. */

    sb_buf_free(&data_out);
    sb_arena_free(&arena);
    return find_client(srv, cid) != NULL;
}

static void on_client_event(sb_loop_t *loop, int fd, uint32_t events, void *ud) {
    (void)loop;
    sb_client_t *c = ud;

    if (events & SB_EV_WRITE) {
        if (!client_flush_tx(c)) {
            client_close(c);
            return;
        }
    }

    if (events & (SB_EV_READ | SB_EV_HUP | SB_EV_ERR)) {
        char tmp[4096];
        for (;;) {
            ssize_t n = read(fd, tmp, sizeof(tmp));
            if (n > 0) {
                size_t off = 0;
                while (off < (size_t)n) {
                    char *nl = memchr(tmp + off, '\n', (size_t)n - off);
                    size_t chunk = nl ? (size_t)(nl - (tmp + off)) : ((size_t)n - off);

                    if (c->discarding_line) {
                        if (nl) {
                            c->discarding_line = false;
                            sb_err_t err;
                            sb_err_set(&err, SB_ERR_BAD_ARGS, "request exceeds 1 MiB limit");
                            uint64_t cid = c->client_id;
                            sb_server_t *srv = c->srv;
                            send_rpc_err(c, 0, &err);
                            if (!find_client(srv, cid)) return;
                        }
                    } else if (c->rx.len + chunk > SB_MAX_RPC_LINE_BYTES) {
                        sb_buf_clear(&c->rx);
                        if (nl) {
                            sb_err_t err;
                            sb_err_set(&err, SB_ERR_BAD_ARGS, "request exceeds 1 MiB limit");
                            uint64_t cid = c->client_id;
                            sb_server_t *srv = c->srv;
                            send_rpc_err(c, 0, &err);
                            if (!find_client(srv, cid)) return;
                        } else {
                            c->discarding_line = true;
                        }
                    } else {
                        if (!sb_buf_append(&c->rx, tmp + off, chunk)) {
                            client_close(c);
                            return;
                        }
                        if (nl) {
                            bool alive = handle_rpc_line(c, c->rx.data ? c->rx.data : "", c->rx.len);
                            if (!alive) return;
                            sb_buf_clear(&c->rx);
                            if (!sb_loop_is_running(c->srv->loop)) {
                                return;
                            }
                        }
                    }

                    off += chunk + (nl ? 1U : 0U);
                }
            } else if (n == 0) {
                client_close(c);
                return;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                client_close(c);
                return;
            }
        }
    }
}

static void on_accept(sb_loop_t *loop, int listen_fd, uint32_t events, void *ud) {
    (void)events;
    sb_server_t *srv = ud;
    for (;;) {
        int cfd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            if (errno == EINTR) continue;
            SB_WARN("server", "unix accept error: %s", strerror(errno));
            return;
        }
        sb_client_t *c = calloc(1, sizeof(*c));
        if (!c) {
            close(cfd);
            return;
        }
        c->srv = srv;
        c->client_id = ++srv->next_client_id;
        c->fd = cfd;
        sb_buf_init(&c->rx);
        sb_buf_init(&c->tx);

        if (!sb_loop_add_fd(loop, cfd, SB_EV_READ, on_client_event, c)) {
            close(cfd);
            free(c);
            return;
        }
        c->next = srv->clients;
        srv->clients = c;
        srv->client_count++;
    }
}

static void on_hypr_reload(void *ud) {
    sb_server_t *srv = ud;
    sb_server_broadcast(srv, "hypr.reloaded", "{}");
}

sb_server_t *sb_server_start(sb_loop_t *loop, const sb_paths_t *paths,
                             const sb_server_opts_t *opts, sb_err_t *err) {
    if (!loop || !paths) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "null loop or paths");
        return NULL;
    }
    if (!sb_paths_ensure_dirs(paths)) {
        sb_err_set(err, SB_ERR_INTERNAL, "failed to create swampbox directories: %s", strerror(errno));
        return NULL;
    }

    int lock_fd = sb_flock_instance(paths->lock_path);
    if (lock_fd < 0) {
        sb_err_set(err, SB_ERR_ENGINE_BUSY, "another swampbox daemon instance is already running");
        return NULL;
    }

    (void)unlink(paths->socket_path);
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        sb_err_set(err, SB_ERR_INTERNAL, "unix socket: %s", strerror(errno));
        close(lock_fd);
        return NULL;
    }

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(paths->socket_path) >= sizeof(sa.sun_path)) {
        sb_err_set(err, SB_ERR_INTERNAL, "socket path too long");
        close(lfd);
        close(lock_fd);
        return NULL;
    }
    memcpy(sa.sun_path, paths->socket_path, strlen(paths->socket_path) + 1);

    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        chmod(paths->socket_path, 0600) != 0 ||
        listen(lfd, 32) != 0) {
        sb_err_set(err, SB_ERR_INTERNAL, "bind/listen %s: %s", paths->socket_path, strerror(errno));
        close(lfd);
        (void)unlink(paths->socket_path);
        close(lock_fd);
        return NULL;
    }

    sb_server_t *srv = calloc(1, sizeof(*srv));
    if (!srv) {
        close(lfd);
        (void)unlink(paths->socket_path);
        close(lock_fd);
        sb_err_set(err, SB_ERR_INTERNAL, "out of memory");
        return NULL;
    }
    srv->loop = loop;
    snprintf(srv->socket_path, sizeof(srv->socket_path), "%s", paths->socket_path);
    srv->lock_fd = lock_fd;
    srv->listen_fd = lfd;
    if (opts) srv->opts = *opts;

    if (!sb_loop_add_fd(loop, lfd, SB_EV_READ, on_accept, srv)) {
        sb_server_free(srv);
        sb_err_set(err, SB_ERR_INTERNAL, "failed to register listener on epoll loop");
        return NULL;
    }

    srv->hypr = sb_hypr_watcher_start(loop, srv->opts.hypr_override_sock, on_hypr_reload, srv);
    SB_INFO("server", "swampbox daemon listening on %s", srv->socket_path);
    return srv;
}

void sb_server_free(sb_server_t *srv) {
    if (!srv) return;
    if (srv->hypr) {
        sb_hypr_watcher_free(srv->hypr);
        srv->hypr = NULL;
    }
    while (srv->clients) {
        client_close(srv->clients);
    }
    if (srv->listen_fd >= 0) {
        sb_loop_del_fd(srv->loop, srv->listen_fd);
        close(srv->listen_fd);
        srv->listen_fd = -1;
    }
    if (srv->socket_path[0] != '\0') {
        (void)unlink(srv->socket_path);
    }
    if (srv->lock_fd >= 0) {
        close(srv->lock_fd);
        srv->lock_fd = -1;
    }
    free(srv);
}

void sb_server_broadcast(sb_server_t *srv, const char *event, const char *data_json) {
    if (!srv || !event || !srv->clients) return;
    bool is_viz = (strcmp(event, "visualizer") == 0);
    if (is_viz && srv->viz_count == 0) return;

    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_str(&jw, "event", event);
    sb_jw_key(&jw, "data");
    if (data_json && *data_json) {
        sb_jw_raw(&jw, data_json, strlen(data_json));
    } else {
        sb_jw_obj_begin(&jw);
        sb_jw_obj_end(&jw);
    }
    sb_jw_obj_end(&jw);
    if (!out.data) {
        sb_buf_free(&out);
        return;
    }

    sb_client_t *c = srv->clients;
    while (c) {
        sb_client_t *next = c->next;
        if (!is_viz || c->viz_subscribed) {
            if (!client_queue_line(c, out.data, out.len, true)) {
                client_close(c);
            }
        }
        c = next;
    }
    sb_buf_free(&out);
}

size_t sb_server_client_count(const sb_server_t *srv) {
    return srv ? srv->client_count : 0;
}

size_t sb_server_viz_subscribers(const sb_server_t *srv) {
    return srv ? srv->viz_count : 0;
}
