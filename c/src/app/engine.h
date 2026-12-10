#ifndef SB_APP_ENGINE_H
#define SB_APP_ENGINE_H

#include "app/server.h"
#include "core/config.h"
#include "core/error.h"
#include "core/loop.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct sb_engine sb_engine_t;

sb_engine_t *sb_engine_new(sb_loop_t *loop, const sb_paths_t *paths,
                           const sb_tuning_t *tuning, sb_err_t *err);
void sb_engine_free(sb_engine_t *eng);

/* Attach server so engine can broadcast events and deliver deferred RPC replies. */
void sb_engine_attach_server(sb_engine_t *eng, sb_server_t *srv);

/* Test configuration hooks (call before engine.start). */
void sb_engine_set_innertube_origin(sb_engine_t *eng, const char *origin);
void sb_engine_set_mpris_enabled(sb_engine_t *eng, bool enabled);

/* RPC and visualizer callbacks to plug into sb_server_opts_t. */
int sb_engine_on_rpc(sb_server_t *srv, uint64_t client_id, uint64_t req_id,
                     const char *op, const sb_json_t *args,
                     sb_buf_t *data_out, sb_err_t *err, void *ud);
void sb_engine_on_viz_change(size_t active_subscribers, void *ud);

/* Stop playback/player cleanly before daemon exit. */
void sb_engine_stop_sync(sb_engine_t *eng);

#endif /* SB_APP_ENGINE_H */
