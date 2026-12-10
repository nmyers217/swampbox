#include "app/cli.h"
#include "core/buf.h"

int main(int argc, char **argv) {
    sb_configure_allocator();
    return sb_cli_main(argc, argv);
}
