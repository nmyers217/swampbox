# Swampbox C11 build system
# Usage:
#   make -C c -j$$(nproc)          # Build stripped release binary (c/build/release/swampbox)
#   make -C c -j$$(nproc) test     # Build and run all unit/integration tests under ASan + UBSan
#   make -C c clean                # Clean Swampbox objects (keeps cached vendor archives)
#   make -C c distclean            # Clean everything including vendor archives

CC ?= gcc
VERSION := $(shell awk -F'"' '/"version":/ {print $$4; exit}' ../manifest.json)
ifeq ($(VERSION),)
  VERSION := 3.4.0
endif

BUILD_DIR := build
REL_DIR   := $(BUILD_DIR)/release
TEST_DIR  := $(BUILD_DIR)/asan

COMMON_FLAGS := -std=c11 -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE \
	-DSB_VERSION=\"$(VERSION)\" -DSB_PLUGIN_ID=\"ogremagi.swampbox\" \
	-Isrc \
	-Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -Wnull-dereference \
	-Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition

REL_CFLAGS := $(COMMON_FLAGS) -Os -DNDEBUG \
	-fno-unwind-tables -fno-asynchronous-unwind-tables \
	-ffunction-sections -fdata-sections -fomit-frame-pointer

REL_LDFLAGS := -Wl,--gc-sections -Wl,--as-needed -Wl,--no-eh-frame-hdr -s
LDLIBS := -lm

ASAN_CFLAGS := $(COMMON_FLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
ASAN_LDFLAGS := -fsanitize=address,undefined

LIB_SRCS := \
	src/core/buf.c \
	src/core/sha1.c \
	src/core/log.c \
	src/core/error.c \
	src/core/config.c \
	src/core/json.c \
	src/core/loop.c \
	src/desktop/hypr.c \
	src/app/server.c \
	src/app/cli.c

MAIN_SRC := src/main.c

REL_LIB_OBJS  := $(patsubst src/%.c,$(REL_DIR)/obj/%.o,$(LIB_SRCS))
REL_MAIN_OBJ  := $(patsubst src/%.c,$(REL_DIR)/obj/%.o,$(MAIN_SRC))
REL_BIN       := $(REL_DIR)/swampbox

ASAN_LIB_OBJS := $(patsubst src/%.c,$(TEST_DIR)/obj/%.o,$(LIB_SRCS))

TEST_SRCS := $(wildcard tests/test_*.c)
TEST_BINS := $(patsubst tests/%.c,$(TEST_DIR)/%,$(TEST_SRCS))

.PHONY: all release test clean distclean

all: release

release: $(REL_BIN)

$(REL_DIR)/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(REL_CFLAGS) -MMD -MP -c $< -o $@

$(REL_BIN): $(REL_LIB_OBJS) $(REL_MAIN_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(REL_LIB_OBJS) $(REL_MAIN_OBJ) $(REL_LDFLAGS) $(LDLIBS) -o $@

$(TEST_DIR)/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(ASAN_CFLAGS) -MMD -MP -c $< -o $@

$(TEST_DIR)/test_%: tests/test_%.c $(ASAN_LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(ASAN_CFLAGS) $< $(ASAN_LIB_OBJS) $(ASAN_LDFLAGS) $(LDLIBS) -o $@

test: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do \
		echo "==> Running $$t (ASan + UBSan)"; \
		ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./$$t; \
	done

clean:
	rm -rf $(REL_DIR) $(TEST_DIR)

distclean:
	rm -rf $(BUILD_DIR)

-include $(REL_LIB_OBJS:.o=.d) $(REL_MAIN_OBJ:.o=.d) $(ASAN_LIB_OBJS:.o=.d)
