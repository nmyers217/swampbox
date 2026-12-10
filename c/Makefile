# Swampbox C11 build system
# Usage:
#   make -C c -j$$(nproc)          # Build stripped release binary (static musl if musl-gcc available)
#   make -C c -j$$(nproc) test     # Build and run all unit/integration tests under ASan + UBSan
#   make -C c clean                # Clean Swampbox objects (keeps cached vendor archives)
#   make -C c distclean            # Clean everything including vendor archives

CC       ?= gcc
AR       ?= ar
MUSL_CC  ?= $(shell command -v musl-gcc 2>/dev/null)
REL_CC   ?= $(if $(MUSL_CC),$(MUSL_CC),$(CC))
IS_MUSL  := $(findstring musl,$(REL_CC))

VERSION := $(shell awk -F'"' '/"version":/ {print $$4; exit}' ../manifest.json)
ifeq ($(VERSION),)
  VERSION := 3.4.0
endif

BUILD_DIR    ?= build
REL_DIR      := $(BUILD_DIR)/release
TEST_DIR     := $(BUILD_DIR)/asan
VENDOR_GEN   := $(BUILD_DIR)/vendor/gen
VENDOR_REL   := $(BUILD_DIR)/vendor/release
VENDOR_ASAN  := $(BUILD_DIR)/vendor/asan

MBEDTLS_INC  := -Ivendor/mbedtls_config -Ivendor/mbedtls/include -Ivendor/mbedtls/library \
                -DMBEDTLS_CONFIG_FILE=\"sb_mbedtls_config.h\" \
                -DMBEDTLS_PSA_CRYPTO_CONFIG_FILE=\"sb_psa_config.h\"
TINFL_INC    := -Ivendor/tinfl
QJS_INC      := -Ivendor/quickjs
OPUS_INC     := -Ivendor/opus/include -Ivendor/opus/celt -Ivendor/opus/silk -Ivendor/opus/silk/float
AAC_INC      := -Ivendor/glint_aac

EJS_ASSETS_H := $(VENDOR_GEN)/ejs_assets.h

COMMON_FLAGS := -std=c11 -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -pthread \
	-DSB_VERSION=\"$(VERSION)\" -DSB_PLUGIN_ID=\"ogremagi.swampbox\" \
	-Isrc -I$(VENDOR_GEN) $(MBEDTLS_INC) $(TINFL_INC) $(QJS_INC) $(OPUS_INC) $(AAC_INC) \
	-Wall -Wextra -Werror -Wpedantic -Wshadow -Wformat=2 -Wnull-dereference \
	-Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition

REL_CFLAGS := $(COMMON_FLAGS) -Oz -DNDEBUG \
	-fno-unwind-tables -fno-asynchronous-unwind-tables \
	-ffunction-sections -fdata-sections -fomit-frame-pointer

ifneq ($(IS_MUSL),)
  REL_LDFLAGS := -static -pthread -Wl,--gc-sections -Wl,--no-eh-frame-hdr -s
else
  REL_LDFLAGS := -pthread -Wl,--gc-sections -Wl,--as-needed -Wl,--no-eh-frame-hdr -Wl,-z,pack-relative-relocs -s
endif
LDLIBS := -lm

ASAN_CFLAGS := $(COMMON_FLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
ASAN_LDFLAGS := -pthread -fsanitize=address,undefined

VENDOR_BASE_FLAGS := -D_POSIX_C_SOURCE=200809L -D_GNU_SOURCE -pthread \
	$(MBEDTLS_INC) $(TINFL_INC) $(QJS_INC) $(OPUS_INC) $(AAC_INC) \
	-DCONFIG_VERSION=\"2025-04-26\" \
	-DOPUS_BUILD -DUSE_ALLOCA -DHAVE_LRINT -DHAVE_LRINTF -DFLOAT_APPROX -w
VENDOR_REL_CFLAGS := $(VENDOR_BASE_FLAGS) -Oz -DNDEBUG \
	-fno-unwind-tables -fno-asynchronous-unwind-tables \
	-ffunction-sections -fdata-sections -fomit-frame-pointer
VENDOR_ASAN_CFLAGS := $(VENDOR_BASE_FLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer

MBEDTLS_SRCS := $(wildcard vendor/mbedtls/library/*.c)
TINFL_SRCS   := vendor/tinfl/miniz_tinfl.c
QJS_SRCS     := vendor/quickjs/quickjs.c vendor/quickjs/dtoa.c \
                vendor/quickjs/libregexp.c vendor/quickjs/libunicode.c
OPUS_SRCS    := $(wildcard vendor/opus/src/*.c) \
                $(wildcard vendor/opus/celt/*.c) \
                $(wildcard vendor/opus/silk/*.c)
AAC_SRCS     := vendor/glint_aac/glint_aac.c
VENDOR_SRCS  := $(MBEDTLS_SRCS) $(TINFL_SRCS) $(QJS_SRCS) $(OPUS_SRCS) $(AAC_SRCS)

VENDOR_REL_OBJS  := $(patsubst vendor/%.c,$(VENDOR_REL)/obj/%.o,$(VENDOR_SRCS))
VENDOR_ASAN_OBJS := $(patsubst vendor/%.c,$(VENDOR_ASAN)/obj/%.o,$(VENDOR_SRCS))
VENDOR_REL_LIB   := $(VENDOR_REL)/libvendor.a
VENDOR_ASAN_LIB  := $(VENDOR_ASAN)/libvendor.a

LIB_SRCS := \
	src/core/buf.c \
	src/core/sha1.c \
	src/core/log.c \
	src/core/error.c \
	src/core/config.c \
	src/core/json.c \
	src/core/model.c \
	src/core/loop.c \
	src/net/dns.c \
	src/net/tls.c \
	src/net/http.c \
	src/net/art.c \
	src/ytm/auth.c \
	src/ytm/innertube.c \
	src/ytm/parse.c \
	src/ytm/qjs.c \
	src/ytm/ejs.c \
	src/ytm/stream.c \
	src/audio/ring.c \
	src/audio/dsp.c \
	src/audio/viz.c \
	src/audio/source.c \
	src/audio/demux.c \
	src/audio/decode.c \
	src/audio/pw.c \
	src/audio/player.c \
	src/desktop/hypr.c \
	src/desktop/audio_ctl.c \
	src/desktop/mpris.c \
	src/app/queue.c \
	src/app/persist.c \
	src/app/offline.c \
	src/app/server.c \
	src/app/engine.c \
	src/app/cli.c

MAIN_SRC := src/main.c

REL_LIB_OBJS  := $(patsubst src/%.c,$(REL_DIR)/obj/%.o,$(LIB_SRCS))
REL_MAIN_OBJ  := $(patsubst src/%.c,$(REL_DIR)/obj/%.o,$(MAIN_SRC))
REL_BIN       := $(REL_DIR)/swampbox

ASAN_LIB_OBJS := $(patsubst src/%.c,$(TEST_DIR)/obj/%.o,$(LIB_SRCS))

TEST_SRCS := $(wildcard tests/test_*.c)
TEST_BINS := $(patsubst tests/%.c,$(TEST_DIR)/%,$(TEST_SRCS))
REL_TEST_BINS := $(patsubst tests/%.c,$(REL_DIR)/tests/%,$(TEST_SRCS))

.PHONY: all release test test-rel clean distclean

all: release

release: $(REL_BIN)

$(EJS_ASSETS_H): vendor/ejs/yt.solver.lib.min.js vendor/ejs/yt.solver.core.min.js
	@mkdir -p $(dir $@)
	@{ \
		echo '#ifndef SB_EJS_ASSETS_H'; \
		echo '#define SB_EJS_ASSETS_H'; \
		echo '#include <stddef.h>'; \
		echo '#include <stdint.h>'; \
		echo 'static const uint8_t SB_EJS_LIB_GZ[] = {'; \
		gzip -9 -n -c vendor/ejs/yt.solver.lib.min.js | od -An -tx1 -v | awk '{for(i=1;i<=NF;i++) printf "0x%s,", $$i; printf "\n"}'; \
		echo '};'; \
		echo 'static const size_t SB_EJS_LIB_GZ_LEN = sizeof(SB_EJS_LIB_GZ);'; \
		echo 'static const uint8_t SB_EJS_CORE_GZ[] = {'; \
		gzip -9 -n -c vendor/ejs/yt.solver.core.min.js | od -An -tx1 -v | awk '{for(i=1;i<=NF;i++) printf "0x%s,", $$i; printf "\n"}'; \
		echo '};'; \
		echo 'static const size_t SB_EJS_CORE_GZ_LEN = sizeof(SB_EJS_CORE_GZ);'; \
		echo '#endif'; \
	} > $@.tmp && mv $@.tmp $@

$(VENDOR_REL)/obj/%.o: vendor/%.c vendor/mbedtls_config/sb_mbedtls_config.h vendor/mbedtls_config/sb_psa_config.h
	@mkdir -p $(dir $@)
	$(REL_CC) $(VENDOR_REL_CFLAGS) -c $< -o $@

$(VENDOR_REL_LIB): $(VENDOR_REL_OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $(VENDOR_REL_OBJS)

$(VENDOR_ASAN)/obj/%.o: vendor/%.c vendor/mbedtls_config/sb_mbedtls_config.h vendor/mbedtls_config/sb_psa_config.h
	@mkdir -p $(dir $@)
	$(CC) $(VENDOR_ASAN_CFLAGS) -c $< -o $@

$(VENDOR_ASAN_LIB): $(VENDOR_ASAN_OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $(VENDOR_ASAN_OBJS)

$(REL_DIR)/obj/ytm/ejs.o: $(EJS_ASSETS_H)
$(TEST_DIR)/obj/ytm/ejs.o: $(EJS_ASSETS_H)

$(REL_DIR)/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(REL_CC) $(REL_CFLAGS) -MMD -MP -c $< -o $@

$(REL_BIN): $(REL_LIB_OBJS) $(REL_MAIN_OBJ) $(VENDOR_REL_LIB)
	@mkdir -p $(dir $@)
	$(REL_CC) $(REL_LIB_OBJS) $(REL_MAIN_OBJ) $(VENDOR_REL_LIB) $(REL_LDFLAGS) $(LDLIBS) -o $@

$(TEST_DIR)/obj/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(ASAN_CFLAGS) -MMD -MP -c $< -o $@

$(TEST_DIR)/test_%: tests/test_%.c $(ASAN_LIB_OBJS) $(VENDOR_ASAN_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(ASAN_CFLAGS) $< $(ASAN_LIB_OBJS) $(VENDOR_ASAN_LIB) $(ASAN_LDFLAGS) $(LDLIBS) -o $@

$(REL_DIR)/tests/test_%: tests/test_%.c $(REL_LIB_OBJS) $(VENDOR_REL_LIB)
	@mkdir -p $(dir $@)
	$(REL_CC) $(REL_CFLAGS) -UNDEBUG $< $(REL_LIB_OBJS) $(VENDOR_REL_LIB) $(REL_LDFLAGS) $(LDLIBS) -o $@

test: $(TEST_BINS)
	@set -e; for t in $(TEST_BINS); do \
		echo "==> Running $$t (ASan + UBSan)"; \
		ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ./$$t; \
	done

test-rel: $(REL_TEST_BINS)
	@set -e; for t in $(REL_TEST_BINS); do \
		echo "==> Running $$t (release / $(REL_CC))"; \
		./$$t; \
	done

clean:
	rm -rf $(REL_DIR) $(TEST_DIR)

distclean:
	rm -rf $(BUILD_DIR)

-include $(REL_LIB_OBJS:.o=.d) $(REL_MAIN_OBJ:.o=.d) $(ASAN_LIB_OBJS:.o=.d)
