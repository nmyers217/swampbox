#include "core/config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *nonempty_env(const char *key) {
    const char *v = getenv(key);
    return (v && *v) ? v : NULL;
}

static uint64_t env_u64_clamped(const char *key, uint64_t def, uint64_t min_v, uint64_t max_v) {
    const char *v = nonempty_env(key);
    if (!v) return def;
    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(v, &end, 10);
    if (errno != 0 || !end || *end != '\0') return def;
    uint64_t val = (uint64_t)parsed;
    if (val < min_v) return min_v;
    if (val > max_v) return max_v;
    return val;
}

static bool path_join(char *dst, size_t cap, const char *base, const char *sub) {
    size_t blen = strlen(base);
    size_t slen = strlen(sub);
    while (blen > 1 && base[blen - 1] == '/') blen--;
    if (blen + 1 + slen + 1 > cap) return false;
    memcpy(dst, base, blen);
    dst[blen] = '/';
    memcpy(dst + blen + 1, sub, slen);
    dst[blen + 1 + slen] = '\0';
    return true;
}

void sb_paths_from_env(sb_paths_t *paths) {
    memset(paths, 0, sizeof(*paths));
    const char *home = nonempty_env("HOME");
    if (!home) home = "/tmp";

    char xdg_data[SB_PATH_MAX];
    const char *e_data = nonempty_env("XDG_DATA_HOME");
    if (e_data) {
        snprintf(xdg_data, sizeof(xdg_data), "%s", e_data);
    } else {
        (void)path_join(xdg_data, sizeof(xdg_data), home, ".local/share");
    }

    char xdg_cache[SB_PATH_MAX];
    const char *e_cache = nonempty_env("XDG_CACHE_HOME");
    if (e_cache) {
        snprintf(xdg_cache, sizeof(xdg_cache), "%s", e_cache);
    } else {
        (void)path_join(xdg_cache, sizeof(xdg_cache), home, ".cache");
    }

    char xdg_runtime[SB_PATH_MAX];
    const char *e_run = nonempty_env("XDG_RUNTIME_DIR");
    if (e_run) {
        snprintf(xdg_runtime, sizeof(xdg_runtime), "%s", e_run);
    } else {
        snprintf(xdg_runtime, sizeof(xdg_runtime), "/tmp/swampbox-runtime-%u", (unsigned)getuid());
    }

    (void)path_join(paths->data_dir, sizeof(paths->data_dir), xdg_data, SB_PLUGIN_ID);

    const char *sb_cache = nonempty_env("SWAMPBOX_CACHE_DIR");
    if (sb_cache) {
        snprintf(paths->cache_dir, sizeof(paths->cache_dir), "%s", sb_cache);
    } else {
        (void)path_join(paths->cache_dir, sizeof(paths->cache_dir), xdg_cache, SB_PLUGIN_ID);
    }

    (void)path_join(paths->art_cache_dir, sizeof(paths->art_cache_dir), paths->cache_dir, "art");
    (void)path_join(paths->offline_cache_dir, sizeof(paths->offline_cache_dir), paths->cache_dir, "offline");

    const char *sb_run = nonempty_env("SWAMPBOX_RUNTIME_DIR");
    if (sb_run) {
        snprintf(paths->runtime_dir, sizeof(paths->runtime_dir), "%s", sb_run);
    } else {
        (void)path_join(paths->runtime_dir, sizeof(paths->runtime_dir), xdg_runtime, SB_PLUGIN_ID);
    }

    (void)path_join(paths->socket_path, sizeof(paths->socket_path), paths->runtime_dir, "bridge.sock");
    (void)path_join(paths->lock_path, sizeof(paths->lock_path), paths->runtime_dir, "bridge.lock");
}

bool sb_mkdir_p(const char *path, unsigned mode) {
    if (!path || !*path) return false;
    char tmp[SB_PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return false;

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, (mode_t)mode) != 0 && errno != EEXIST) {
        return false;
    }
    (void)chmod(tmp, (mode_t)mode);
    return true;
}

bool sb_paths_ensure_dirs(const sb_paths_t *paths) {
    return sb_mkdir_p(paths->data_dir, 0700) &&
           sb_mkdir_p(paths->cache_dir, 0700) &&
           sb_mkdir_p(paths->art_cache_dir, 0700) &&
           sb_mkdir_p(paths->offline_cache_dir, 0700) &&
           sb_mkdir_p(paths->runtime_dir, 0700);
}

void sb_tuning_from_env(sb_tuning_t *tuning) {
    tuning->signin_max_seconds = env_u64_clamped("SWAMPBOX_SIGNIN_MAX", 600, 10, 3600);
    tuning->art_cache_max_bytes = env_u64_clamped("SWAMPBOX_ART_CACHE_MB", 150, 10, 2000) * 1024ULL * 1024ULL;
    tuning->art_fetch_concurrency = (size_t)env_u64_clamped("SWAMPBOX_ART_CONCURRENCY", 6, 1, 16);
    tuning->offline_cache_max_bytes = env_u64_clamped("SWAMPBOX_OFFLINE_CACHE_MB", 2048, 0, 102400) * 1024ULL * 1024ULL;
    tuning->offline_download_concurrency = (size_t)env_u64_clamped("SWAMPBOX_OFFLINE_CONCURRENCY", 2, 1, 6);
}

bool sb_write_atomic(const char *path, const void *data, size_t len, unsigned mode) {
    if (!path || !*path) return false;
    char parent[SB_PATH_MAX];
    int pn = snprintf(parent, sizeof(parent), "%s", path);
    if (pn <= 0 || (size_t)pn >= sizeof(parent)) return false;
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        if (!sb_mkdir_p(parent, 0700)) return false;
    }

    char tmp[SB_PATH_MAX];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    if (tn <= 0 || (size_t)tn >= sizeof(tmp)) return false;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, (mode_t)mode);
    if (fd < 0) return false;

    const uint8_t *p = (const uint8_t *)data;
    size_t rem = len;
    while (rem > 0) {
        ssize_t w = write(fd, p, rem);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return false;
        }
        p += (size_t)w;
        rem -= (size_t)w;
    }
    (void)fchmod(fd, (mode_t)mode);
    if (close(fd) != 0) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

char *sb_read_file(const char *path, size_t max_bytes, size_t *out_len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > (uint64_t)max_bytes) {
        close(fd);
        return NULL;
    }
    size_t size = (size_t)st.st_size;
    char *buf = malloc(size + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    size_t pos = 0;
    while (pos < size) {
        ssize_t r = read(fd, buf + pos, size - pos);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) break;
        pos += (size_t)r;
    }
    close(fd);
    buf[pos] = '\0';
    if (out_len) *out_len = pos;
    return buf;
}

bool sb_remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        return errno == ENOENT;
    }
    if (!S_ISDIR(st.st_mode)) {
        return unlink(path) == 0;
    }
    DIR *d = opendir(path);
    if (!d) return false;
    bool ok = true;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[SB_PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n <= 0 || (size_t)n >= sizeof(child)) {
            ok = false;
            continue;
        }
        if (!sb_remove_tree(child)) ok = false;
    }
    closedir(d);
    if (rmdir(path) != 0) ok = false;
    return ok;
}

int sb_flock_instance(const char *lock_path) {
    int fd = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool is_exec_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0;
}

bool sb_pick_browser(const char *configured, char *out, size_t out_cap) {
    if (configured && *configured) {
        while (*configured == ' ' || *configured == '\t') configured++;
        if (*configured == '/' && is_exec_file(configured)) {
            int n = snprintf(out, out_cap, "%s", configured);
            return n > 0 && (size_t)n < out_cap;
        }
    }
    static const char *const candidates[] = {
        "/usr/bin/chromium",
        "/usr/bin/google-chrome-stable",
        "/usr/bin/brave",
        "/usr/bin/brave-browser",
        "/usr/bin/vivaldi-stable",
        "/usr/bin/microsoft-edge-stable",
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (is_exec_file(candidates[i])) {
            int n = snprintf(out, out_cap, "%s", candidates[i]);
            return n > 0 && (size_t)n < out_cap;
        }
    }
    return false;
}
