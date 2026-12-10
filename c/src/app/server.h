#ifndef SB_APP_SERVER_H
#define SB_APP_SERVER_H

#include "core/buf.h"
#include "core/config.h"
#include "core/error.h"
#include "core/json.h"
#include "core/loop.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SB_MAX_RPC_LINE_BYTES (1024U * 1024U)

/* Return codes for sb_rpc_async_fn. */
#define SB_RPC_ERR      0
#define SB_RPC_OK       1
#define SB_RPC_DEFERRED 2

typedef struct sb_server sb_server_t;

/*
 * Synchronous RPC dispatch callback (used by lightweight handlers/tests).
 * On success, write a JSON value into `data_out` and return true.
 * On failure, populate `err` and return false.
 */
typedef bool (*sb_rpc_handler_fn)(const char *op, const sb_json_t *args,
                                  sb_buf_t *data_out, sb_err_t *err, void *ud);

/*
 * Async-capable RPC dispatch callback.
 * Returns SB_RPC_OK (reply written to data_out), SB_RPC_ERR (error in err),
 * or SB_RPC_DEFERRED (handler will later call sb_server_reply_ok/err on loop thread).
 */
typedef int (*sb_rpc_async_fn)(sb_server_t *srv, uint64_t client_id, uint64_t req_id,
                               const char *op, const sb_json_t *args,
                               sb_buf_t *data_out, sb_err_t *err, void *ud);

typedef void (*sb_viz_change_fn)(size_t active_subscribers, void *ud);

typedef struct {
    sb_rpc_handler_fn on_rpc;
    sb_rpc_async_fn on_rpc_async;
    sb_viz_change_fn on_viz_change;
    void *ud;
    const char *hypr_override_sock; /* Optional: override Hyprland socket2 path in tests */
} sb_server_opts_t;

sb_server_t *sb_server_start(sb_loop_t *loop, const sb_paths_t *paths,
                             const sb_server_opts_t *opts, sb_err_t *err);
void sb_server_free(sb_server_t *srv);

/* Complete a deferred RPC (must be called on the loop thread). Safe if client disconnected. */
void sb_server_reply_ok(sb_server_t *srv, uint64_t client_id, uint64_t req_id,
                        const char *data_json, size_t data_len);
void sb_server_reply_err(sb_server_t *srv, uint64_t client_id, uint64_t req_id,
                         const sb_err_t *err);

/* Broadcast a push event `{"event":event,"data":<data_json>}\n` to connected clients. */
void sb_server_broadcast(sb_server_t *srv, const char *event, const char *data_json);

size_t sb_server_client_count(const sb_server_t *srv);
size_t sb_server_viz_subscribers(const sb_server_t *srv);

/* Run full daemon lifecycle until SIGTERM/SIGINT/bridge.quit. */
int sb_run_daemon(const sb_paths_t *paths, const sb_tuning_t *tuning);

#endif /* SB_APP_SERVER_H */
