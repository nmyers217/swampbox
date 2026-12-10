#include "desktop/audio_ctl.h"
#include "core/buf.h"
#include "core/json.h"
#include "core/log.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static bool run_cmd_capture(const char *const argv[], sb_buf_t *out, int *exit_code) {
    if (exit_code) *exit_code = -1;
    int pfd[2];
    if (pipe(pfd) != 0) return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }
    if (pid == 0) {
        close(pfd[0]);
        (void)dup2(pfd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            (void)dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(pfd[1]);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }

    close(pfd[1]);
    if (out) {
        char tmp[4096];
        for (;;) {
            ssize_t n = read(pfd[0], tmp, sizeof(tmp));
            if (n > 0) {
                if (out->len + (size_t)n <= 2U * 1024U * 1024U) {
                    (void)sb_buf_append(out, tmp, (size_t)n);
                }
            } else if (n == 0) {
                break;
            } else if (errno != EINTR) {
                break;
            }
        }
    }
    close(pfd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (exit_code) {
        *exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool pid_is_descendant(uint32_t candidate, uint32_t root_pid) {
    if (candidate == root_pid) return true;
    uint32_t cur = candidate;
    for (int depth = 0; depth < 16 && cur > 1; depth++) {
        char path[64];
        snprintf(path, sizeof(path), "/proc/%u/stat", cur);
        FILE *f = fopen(path, "r");
        if (!f) return false;
        char buf[512];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        char *rp = strrchr(buf, ')');
        if (!rp || !rp[1] || !rp[2]) return false;
        /* Fields after ") ": state ppid ... */
        unsigned int ppid = 0;
        char st = 0;
        if (sscanf(rp + 2, "%c %u", &st, &ppid) != 2) return false;
        if (ppid == root_pid) return true;
        if (ppid == cur || ppid <= 1) return false;
        cur = ppid;
    }
    return false;
}

bool sb_audio_move_streams(uint32_t pid, const char *sink, size_t *moved_out, sb_err_t *err) {
    if (moved_out) *moved_out = 0;
    if (!sink || !sink[0]) {
        sb_err_set(err, SB_ERR_BAD_ARGS, "sink name required");
        return false;
    }

    const char *pactl = "/usr/bin/pactl";
    if (access(pactl, X_OK) != 0) {
        sb_err_set(err, SB_ERR_INTERNAL, "pactl not found");
        return false;
    }

    sb_buf_t out;
    sb_buf_init(&out);
    const char *list_argv[] = { pactl, "-f", "json", "list", "sink-inputs", NULL };
    int rc = 0;
    if (!run_cmd_capture(list_argv, &out, &rc) || !out.data) {
        sb_buf_free(&out);
        sb_err_set(err, SB_ERR_INTERNAL, "pactl list sink-inputs failed");
        return false;
    }

    sb_arena_t arena;
    sb_arena_init(&arena, 8192);
    sb_json_t *arr = sb_json_parse(&arena, out.data, out.len, NULL, 0);
    sb_buf_free(&out);
    if (!arr || arr->type != SB_JSON_ARR) {
        sb_arena_free(&arena);
        return true;
    }

    size_t moved = 0;
    for (size_t i = 0; i < arr->u.arr.len; i++) {
        const sb_json_t *item = arr->u.arr.items[i];
        if (!item || item->type != SB_JSON_OBJ) continue;

        uint64_t idx = 0;
        if (!sb_json_as_u64(sb_json_obj_get(item, "index"), &idx)) continue;

        const sb_json_t *props = sb_json_obj_get(item, "properties");
        const char *pid_str = NULL;
        if (!props || props->type != SB_JSON_OBJ ||
            !sb_json_as_str(sb_json_obj_get(props, "application.process.id"), &pid_str, NULL) ||
            !pid_str || !pid_str[0]) {
            continue;
        }
        unsigned long spid = strtoul(pid_str, NULL, 10);
        if (spid == 0 || !pid_is_descendant((uint32_t)spid, pid)) continue;

        char idx_str[32];
        snprintf(idx_str, sizeof(idx_str), "%llu", (unsigned long long)idx);
        const char *mv_argv[] = { pactl, "move-sink-input", idx_str, sink, NULL };
        if (run_cmd_capture(mv_argv, NULL, &rc)) {
            moved++;
        } else {
            SB_WARN("audio_ctl", "failed to move sink-input %s to %s", idx_str, sink);
        }
    }

    sb_arena_free(&arena);
    if (moved_out) *moved_out = moved;
    return true;
}
