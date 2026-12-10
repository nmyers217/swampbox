#ifndef SB_DESKTOP_HYPR_H
#define SB_DESKTOP_HYPR_H

#include "core/loop.h"

#include <stdbool.h>

typedef struct sb_hypr_watcher sb_hypr_watcher_t;
typedef void (*sb_hypr_reload_cb)(void *ud);

/* Start watching Hyprland's .socket2.sock (or override_sock in tests) on loop. */
sb_hypr_watcher_t *sb_hypr_watcher_start(sb_loop_t *loop, const char *override_sock,
                                         sb_hypr_reload_cb cb, void *ud);
void sb_hypr_watcher_free(sb_hypr_watcher_t *w);

#endif /* SB_DESKTOP_HYPR_H */
