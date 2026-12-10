#include "app/cli.h"
#include "core/buf.h"
#include "ytm/ejs.h"

#include <signal.h>
#include <string.h>

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    sb_configure_allocator();
    if (argc >= 3 && strcmp(argv[1], "__ejs-worker") == 0) {
        return sb_ejs_worker_main_stdio(argv[2]);
    }
    return sb_cli_main(argc, argv);
}
