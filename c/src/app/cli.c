#include "app/cli.h"
#include "app/server.h"
#include "core/buf.h"
#include "core/json.h"
#include "core/log.h"
#include "ytm/ejs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static const char USAGE[] =
    "Swampbox YouTube Music daemon and CLI for Omarchy\n"
    "\n"
    "Usage: swampbox <COMMAND>\n"
    "\n"
    "Commands:\n"
    "  daemon         Run the native C11 daemon and Unix-socket RPC bridge\n"
    "  toggle         Toggle the Swampbox panel in omarchy-shell\n"
    "  open           Open the Swampbox panel\n"
    "  close          Close the Swampbox panel\n"
    "  play-pause     Toggle play/pause\n"
    "  next           Skip to next track\n"
    "  prev           Go to previous track\n"
    "  like           Toggle like on the current track\n"
    "  volume <LVL>   Set or adjust volume (e.g. 40, +5, -5)\n"
    "  status         Print a concise one-line status summary\n"
    "  quit           Stop the engine and shut down the daemon\n"
    "  call <OP> [JSON]  Send any raw JSON-RPC op to the daemon\n"
    "  events         Stream push events until Ctrl+C\n"
    "  audio-move <SINK>  Move PipeWire stream to a sink\n"
    "  offline <CMD>  Manage offline cache (status|pin-current|pin-liked|play|clear)\n"
    "  uninstall      Stop daemon and remove all local data/caches\n"
    "  -V, --version  Print version\n"
    "  -h, --help     Print help";

static int connect_unix_sync(const char *sock_path, char *err_buf, size_t err_cap) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "socket: %s", strerror(errno));
        return -1;
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(sa.sun_path)) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "socket path too long");
        close(fd);
        return -1;
    }
    memcpy(sa.sun_path, sock_path, strlen(sock_path) + 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "cannot connect to %s: %s", sock_path, strerror(errno));
        }
        close(fd);
        return -1;
    }
    return fd;
}

static bool write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += (size_t)w;
    }
    return true;
}

char *sb_cli_rpc_raw(const sb_paths_t *paths, const char *op, const char *args_json,
                     char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    int fd = connect_unix_sync(paths->socket_path, err_buf, err_cap);
    if (fd < 0) return NULL;

    sb_buf_t req;
    sb_buf_init(&req);
    sb_jw_t jw;
    sb_jw_init(&jw, &req, false);
    sb_jw_obj_begin(&jw);
    sb_jw_kv_u64(&jw, "id", 1);
    sb_jw_kv_str(&jw, "op", op);
    sb_jw_key(&jw, "args");
    if (args_json && *args_json) {
        sb_jw_raw(&jw, args_json, strlen(args_json));
    } else {
        sb_jw_obj_begin(&jw);
        sb_jw_obj_end(&jw);
    }
    sb_jw_obj_end(&jw);
    sb_buf_append_ch(&req, '\n');

    bool sent = req.data && write_all(fd, req.data, req.len);
    sb_buf_free(&req);
    if (!sent) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "write failed: %s", strerror(errno));
        close(fd);
        return NULL;
    }

    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "fdopen failed");
        return NULL;
    }

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    while ((nread = getline(&line, &cap, fp)) > 0) {
        size_t len = (size_t)nread;
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        sb_arena_t arena;
        sb_arena_init(&arena, 4096);
        sb_json_t *v = sb_json_parse(&arena, line, len, NULL, 0);
        uint64_t rid = 0;
        bool matched = v && sb_json_as_u64(sb_json_obj_get(v, "id"), &rid) && rid == 1;
        sb_arena_free(&arena);
        if (matched) {
            fclose(fp);
            return line;
        }
    }

    free(line);
    fclose(fp);
    if (err_buf && err_cap) snprintf(err_buf, err_cap, "daemon closed socket before replying");
    return NULL;
}

static int print_pretty_json_line(const char *raw) {
    sb_arena_t arena;
    sb_arena_init(&arena, 4096);
    sb_json_t *v = sb_json_parse(&arena, raw, strlen(raw), NULL, 0);
    if (!v) {
        puts(raw);
        sb_arena_free(&arena);
        return 0;
    }
    sb_buf_t out;
    sb_buf_init(&out);
    sb_jw_t jw;
    sb_jw_init(&jw, &out, true);
    sb_jw_value(&jw, v);
    if (out.data) {
        puts(out.data);
    }
    sb_buf_free(&out);
    sb_arena_free(&arena);
    return 0;
}

static int spawn_wait(const char *prog, char *const argv[], bool silence_output) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (silence_output) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
            } else {
                dup2(devnull, STDOUT_FILENO);
            }
            if (devnull > 2) close(devnull);
        }
        execvp(prog, argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
}

static int run_shell_ipc(const char *action) {
    char *argv[] = {
        "/usr/share/omarchy/bin/omarchy-shell",
        SB_PLUGIN_ID,
        (char *)action,
        NULL
    };
    int rc = spawn_wait(argv[0], argv, false);
    if (rc != 0) {
        fprintf(stderr, "swampbox: omarchy-shell exited with %d\n", rc);
        return 1;
    }
    return 0;
}

static int run_events(const sb_paths_t *paths) {
    char err[256];
    int fd = connect_unix_sync(paths->socket_path, err, sizeof(err));
    if (fd < 0) {
        fprintf(stderr, "swampbox: %s\n", err);
        return 1;
    }
    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return 1;
    }
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, fp) > 0) {
        fputs(line, stdout);
        fflush(stdout);
    }
    free(line);
    fclose(fp);
    return 0;
}

static int run_offline_cmd(int argc, char **argv, const sb_paths_t *paths) {
    const char *sub = (argc > 0) ? argv[0] : "status";
    char err[256];

    if (strcmp(sub, "status") == 0) {
        char *resp = sb_cli_rpc_raw(paths, "offline.status", "{}", err, sizeof(err));
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        int rc = print_pretty_json_line(resp);
        free(resp);
        return rc;
    }
    if (strcmp(sub, "pin-current") == 0) {
        char *hello = sb_cli_rpc_raw(paths, "hello", "{}", err, sizeof(err));
        if (!hello) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        sb_arena_t arena;
        sb_arena_init(&arena, 4096);
        sb_json_t *v = sb_json_parse(&arena, hello, strlen(hello), NULL, 0);
        const char *vid = sb_json_str(sb_json_ptr(v, "/data/player/videoId"), "");
        if (!*vid) {
            fprintf(stderr, "swampbox: no track loaded\n");
            sb_arena_free(&arena);
            free(hello);
            return 1;
        }
        sb_buf_t args;
        sb_buf_init(&args);
        sb_jw_t jw;
        sb_jw_init(&jw, &args, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "videoId", vid);
        sb_jw_obj_end(&jw);
        sb_arena_free(&arena);
        free(hello);

        char *resp = sb_cli_rpc_raw(paths, "offline.pin", args.data, err, sizeof(err));
        sb_buf_free(&args);
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        int rc = print_pretty_json_line(resp);
        free(resp);
        return rc;
    }
    if (strcmp(sub, "pin-liked") == 0) {
        char *resp = sb_cli_rpc_raw(
            paths, "offline.pin",
            "{\"collectionId\":\"liked\",\"kind\":\"liked\",\"title\":\"Liked Songs\"}",
            err, sizeof(err));
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        int rc = print_pretty_json_line(resp);
        free(resp);
        return rc;
    }
    if (strcmp(sub, "play") == 0) {
        bool shuffle = false;
        const char *collection = NULL;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--shuffle") == 0) {
                shuffle = true;
            } else if (strcmp(argv[i], "--collection") == 0) {
                if (i + 1 >= argc) {
                    fprintf(stderr, "swampbox: --collection requires a value\n");
                    return 1;
                }
                collection = argv[++i];
            } else if (strncmp(argv[i], "--collection=", 13) == 0) {
                collection = argv[i] + 13;
            } else {
                fprintf(stderr, "swampbox: unknown offline play option: %s\n", argv[i]);
                return 1;
            }
        }
        sb_buf_t args;
        sb_buf_init(&args);
        sb_jw_t jw;
        sb_jw_init(&jw, &args, false);
        sb_jw_obj_begin(&jw);
        if (shuffle) sb_jw_kv_bool(&jw, "shuffle", true);
        if (collection) sb_jw_kv_str(&jw, "collectionId", collection);
        sb_jw_obj_end(&jw);
        char *resp = sb_cli_rpc_raw(paths, "offline.play", args.data, err, sizeof(err));
        sb_buf_free(&args);
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        int rc = print_pretty_json_line(resp);
        free(resp);
        return rc;
    }
    if (strcmp(sub, "clear") == 0) {
        char *resp = sb_cli_rpc_raw(paths, "offline.clear", "{}", err, sizeof(err));
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        int rc = print_pretty_json_line(resp);
        free(resp);
        return rc;
    }

    fprintf(stderr, "swampbox: unknown offline subcommand: %s "
                    "(expected status|pin-current|pin-liked|play|clear)\n", sub);
    return 1;
}

static void run_uninstall(const sb_paths_t *paths) {
    char *resp = sb_cli_rpc_raw(paths, "bridge.quit", "{}", NULL, 0);
    free(resp);

    static const char *const actions[2] = { "stop", "reset-failed" };
    for (int i = 0; i < 2; i++) {
        char *argv[] = { "systemctl", "--user", (char *)actions[i], "ogremagi-swampbox-engine", NULL };
        (void)spawn_wait("systemctl", argv, true);
    }

    const char *dirs[3] = { paths->data_dir, paths->cache_dir, paths->runtime_dir };
    for (int i = 0; i < 3; i++) {
        if (access(dirs[i], F_OK) == 0) {
            if (sb_remove_tree(dirs[i])) {
                printf("removed %s\n", dirs[i]);
            } else {
                fprintf(stderr, "warning: could not remove %s\n", dirs[i]);
            }
        }
    }

    printf("\nSwampbox daemon stopped and local data/caches removed.\n"
           "To finish removing the Omarchy plugin, run:\n"
           "  omarchy plugin remove %s\n"
           "  omarchy restart shell\n", SB_PLUGIN_ID);
}

int sb_cli_main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "swampbox: %s\n", USAGE);
        return 1;
    }

    const char *cmd = argv[1];
    if (strcmp(cmd, "-V") == 0 || strcmp(cmd, "--version") == 0) {
        printf("swampbox %s\n", SB_VERSION);
        return 0;
    }
    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "help") == 0) {
        puts(USAGE);
        return 0;
    }

    sb_log_init();
    sb_paths_t paths;
    sb_paths_from_env(&paths);
    char err[256];

    if (strcmp(cmd, "daemon") == 0) {
        sb_ejs_set_subprocess_mode(true);
        sb_tuning_t tuning;
        sb_tuning_from_env(&tuning);
        return sb_run_daemon(&paths, &tuning);
    }
    if (strcmp(cmd, "toggle") == 0 || strcmp(cmd, "open") == 0 || strcmp(cmd, "close") == 0) {
        return run_shell_ipc(cmd);
    }
    if (strcmp(cmd, "play-pause") == 0 || strcmp(cmd, "next") == 0 || strcmp(cmd, "prev") == 0) {
        const char *action = (strcmp(cmd, "play-pause") == 0) ? "toggle"
                           : (strcmp(cmd, "next") == 0)       ? "next"
                                                              : "previous";
        char args[64];
        snprintf(args, sizeof(args), "{\"action\":\"%s\"}", action);
        char *resp = sb_cli_rpc_raw(&paths, "transport", args, err, sizeof(err));
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        free(resp);
        return 0;
    }
    if (strcmp(cmd, "like") == 0) {
        char *hello = sb_cli_rpc_raw(&paths, "hello", "{}", err, sizeof(err));
        if (!hello) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        sb_arena_t arena;
        sb_arena_init(&arena, 4096);
        sb_json_t *v = sb_json_parse(&arena, hello, strlen(hello), NULL, 0);
        const char *vid = sb_json_str(sb_json_ptr(v, "/data/player/videoId"), "");
        const char *cur = sb_json_str(sb_json_ptr(v, "/data/player/like"), "INDIFFERENT");
        if (!*vid) {
            fprintf(stderr, "swampbox: no track loaded\n");
            sb_arena_free(&arena);
            free(hello);
            return 1;
        }
        const char *next = (strcmp(cur, "LIKE") == 0) ? "INDIFFERENT" : "LIKE";
        sb_buf_t args;
        sb_buf_init(&args);
        sb_jw_t jw;
        sb_jw_init(&jw, &args, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "videoId", vid);
        sb_jw_kv_str(&jw, "status", next);
        sb_jw_obj_end(&jw);
        sb_arena_free(&arena);
        free(hello);

        char *resp = sb_cli_rpc_raw(&paths, "like", args.data, err, sizeof(err));
        sb_buf_free(&args);
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        free(resp);
        return 0;
    }
    if (strcmp(cmd, "volume") == 0) {
        if (argc < 3) {
            fprintf(stderr, "swampbox: usage: swampbox volume <0-100|+N|-N>\n");
            return 1;
        }
        const char *lvl = argv[2];
        char *end = NULL;
        errno = 0;
        long long val = strtoll(lvl, &end, 10);
        if (errno != 0 || !end || *end != '\0') {
            fprintf(stderr, "swampbox: invalid volume value\n");
            return 1;
        }
        long long target = val;
        if (lvl[0] == '+' || lvl[0] == '-') {
            char *hello = sb_cli_rpc_raw(&paths, "hello", "{}", err, sizeof(err));
            if (!hello) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
            sb_arena_t arena;
            sb_arena_init(&arena, 4096);
            sb_json_t *v = sb_json_parse(&arena, hello, strlen(hello), NULL, 0);
            int64_t cur = 50;
            (void)sb_json_as_i64(sb_json_ptr(v, "/data/player/volume"), &cur);
            sb_arena_free(&arena);
            free(hello);
            target = (long long)cur + val;
        }
        if (target < 0) target = 0;
        if (target > 100) target = 100;
        char args[64];
        snprintf(args, sizeof(args), "{\"level\":%lld}", target);
        char *resp = sb_cli_rpc_raw(&paths, "volume", args, err, sizeof(err));
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        free(resp);
        return 0;
    }
    if (strcmp(cmd, "status") == 0) {
        char *hello = sb_cli_rpc_raw(&paths, "hello", "{}", err, sizeof(err));
        if (!hello) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        sb_arena_t arena;
        sb_arena_init(&arena, 4096);
        sb_json_t *v = sb_json_parse(&arena, hello, strlen(hello), NULL, 0);
        const char *eng = sb_json_str(sb_json_ptr(v, "/data/engine/status"), "unknown");
        bool signed_in = false;
        (void)sb_json_as_bool(sb_json_ptr(v, "/data/account/signedIn"), &signed_in);
        const char *pstate = sb_json_str(sb_json_ptr(v, "/data/player/state"), "idle");
        const char *title = sb_json_str(sb_json_ptr(v, "/data/player/title"), "");
        const char *artist = sb_json_str(sb_json_ptr(v, "/data/player/artist"), "");
        if (!*title) {
            printf("engine %s · %s · %s\n", eng, signed_in ? "signed in" : "signed out", pstate);
        } else {
            printf("engine %s · %s · %s: %s — %s\n",
                   eng, signed_in ? "signed in" : "signed out", pstate, title, artist);
        }
        sb_arena_free(&arena);
        free(hello);
        return 0;
    }
    if (strcmp(cmd, "quit") == 0) {
        char *resp = sb_cli_rpc_raw(&paths, "bridge.quit", "{}", err, sizeof(err));
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        free(resp);
        return 0;
    }
    if (strcmp(cmd, "call") == 0) {
        if (argc < 3) {
            fprintf(stderr, "swampbox: usage: swampbox call <op> [json]\n");
            return 1;
        }
        const char *raw = (argc >= 4) ? argv[3] : "{}";
        sb_arena_t arena;
        sb_arena_init(&arena, 2048);
        char perr[128];
        sb_json_t *parsed = sb_json_parse(&arena, raw, strlen(raw), perr, sizeof(perr));
        if (!parsed) {
            fprintf(stderr, "swampbox: invalid JSON args: %s\n", perr);
            sb_arena_free(&arena);
            return 1;
        }
        sb_arena_free(&arena);
        char *resp = sb_cli_rpc_raw(&paths, argv[2], raw, err, sizeof(err));
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        int rc = print_pretty_json_line(resp);
        free(resp);
        return rc;
    }
    if (strcmp(cmd, "events") == 0) {
        return run_events(&paths);
    }
    if (strcmp(cmd, "audio-move") == 0) {
        if (argc < 3) {
            fprintf(stderr, "swampbox: usage: swampbox audio-move <sink>\n");
            return 1;
        }
        sb_buf_t args;
        sb_buf_init(&args);
        sb_jw_t jw;
        sb_jw_init(&jw, &args, false);
        sb_jw_obj_begin(&jw);
        sb_jw_kv_str(&jw, "sink", argv[2]);
        sb_jw_obj_end(&jw);
        char *resp = sb_cli_rpc_raw(&paths, "audio.move", args.data, err, sizeof(err));
        sb_buf_free(&args);
        if (!resp) { fprintf(stderr, "swampbox: %s\n", err); return 1; }
        int rc = print_pretty_json_line(resp);
        free(resp);
        return rc;
    }
    if (strcmp(cmd, "offline") == 0) {
        return run_offline_cmd(argc - 2, argv + 2, &paths);
    }
    if (strcmp(cmd, "uninstall") == 0) {
        run_uninstall(&paths);
        return 0;
    }

    fprintf(stderr, "swampbox: unknown command: %s\n\n%s\n", cmd, USAGE);
    return 1;
}
