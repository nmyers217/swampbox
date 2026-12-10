#ifndef SB_APP_CLI_H
#define SB_APP_CLI_H

#include "core/config.h"

#include <stdbool.h>
#include <stddef.h>

/* Execute CLI command (argv[1..argc]). Returns process exit code (0 on success). */
int sb_cli_main(int argc, char **argv);

/* Synchronous single RPC call helper (also used by tests). Caller frees returned JSON line. */
char *sb_cli_rpc_raw(const sb_paths_t *paths, const char *op, const char *args_json,
                     char *err_buf, size_t err_cap);

#endif /* SB_APP_CLI_H */
