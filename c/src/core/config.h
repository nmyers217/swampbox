#ifndef SB_CORE_CONFIG_H
#define SB_CORE_CONFIG_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef SB_PLUGIN_ID
#define SB_PLUGIN_ID "ogremagi.swampbox"
#endif

#ifndef SB_VERSION
#define SB_VERSION "4.0.1"
#endif

#define SB_PATH_MAX 1024

typedef struct {
    char data_dir[SB_PATH_MAX];
    char cache_dir[SB_PATH_MAX];
    char art_cache_dir[SB_PATH_MAX];
    char offline_cache_dir[SB_PATH_MAX];
    char runtime_dir[SB_PATH_MAX];
    char socket_path[SB_PATH_MAX];
    char lock_path[SB_PATH_MAX];
} sb_paths_t;

typedef struct {
    uint64_t signin_max_seconds;
    uint64_t art_cache_max_bytes;
    size_t art_fetch_concurrency;
    uint64_t offline_cache_max_bytes;
    size_t offline_download_concurrency;
} sb_tuning_t;

void sb_paths_from_env(sb_paths_t *paths);
bool sb_paths_ensure_dirs(const sb_paths_t *paths);
void sb_tuning_from_env(sb_tuning_t *tuning);

bool sb_mkdir_p(const char *path, unsigned mode);
bool sb_write_atomic(const char *path, const void *data, size_t len, unsigned mode);
char *sb_read_file(const char *path, size_t max_bytes, size_t *out_len);
bool sb_remove_tree(const char *path);

/* Acquire exclusive non-blocking flock on lock_path. Returns open fd >= 0, or -1 if busy/error. */
int sb_flock_instance(const char *lock_path);

/* Pick preferred Chromium-family browser executable path. Returns true if found. */
bool sb_pick_browser(const char *configured, char *out, size_t out_cap);

#endif /* SB_CORE_CONFIG_H */
