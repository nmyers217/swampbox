#include "core/buf.h"

#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void sb_buf_init(sb_buf_t *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void sb_buf_free(sb_buf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void sb_buf_clear(sb_buf_t *b) {
    b->len = 0;
    if (b->data) {
        b->data[0] = '\0';
    }
}

bool sb_buf_reserve(sb_buf_t *b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 1) {
        return false;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap) {
        return true;
    }
    size_t new_cap = b->cap ? b->cap : 64;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }
    char *p = realloc(b->data, new_cap);
    if (!p) {
        return false;
    }
    b->data = p;
    b->cap = new_cap;
    b->data[b->len] = '\0';
    return true;
}

bool sb_buf_append(sb_buf_t *b, const void *src, size_t n) {
    if (n == 0) {
        return true;
    }
    if (!sb_buf_reserve(b, n)) {
        return false;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

bool sb_buf_append_str(sb_buf_t *b, const char *s) {
    if (!s) {
        return true;
    }
    return sb_buf_append(b, s, strlen(s));
}

bool sb_buf_append_ch(sb_buf_t *b, char c) {
    if (!sb_buf_reserve(b, 1)) {
        return false;
    }
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
    return true;
}

bool sb_buf_appendf(sb_buf_t *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) {
        va_end(ap2);
        return false;
    }
    if (!sb_buf_reserve(b, (size_t)need)) {
        va_end(ap2);
        return false;
    }
    int wrote = vsnprintf(b->data + b->len, (size_t)need + 1, fmt, ap2);
    va_end(ap2);
    if (wrote < 0) {
        return false;
    }
    b->len += (size_t)wrote;
    return true;
}

char *sb_buf_detach(sb_buf_t *b, size_t *out_len) {
    if (!b->data) {
        char *empty = calloc(1, 1);
        if (out_len) {
            *out_len = 0;
        }
        return empty;
    }
    char *p = b->data;
    if (out_len) {
        *out_len = b->len;
    }
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    return p;
}

/* ---- Arena ---- */

struct sb_arena_block {
    struct sb_arena_block *next;
    size_t cap;
    size_t used;
    uint8_t data[];
};

void sb_arena_init(sb_arena_t *a, size_t block_size) {
    a->head = NULL;
    a->default_block_size = block_size >= 256 ? block_size : 4096;
}

void sb_arena_free(sb_arena_t *a) {
    sb_arena_block_t *blk = a->head;
    while (blk) {
        sb_arena_block_t *next = blk->next;
        free(blk);
        blk = next;
    }
    a->head = NULL;
}

void sb_arena_reset(sb_arena_t *a) {
    if (!a->head) {
        return;
    }
    /* Keep the first block warm, free overflow blocks back to the OS. */
    sb_arena_block_t *blk = a->head->next;
    while (blk) {
        sb_arena_block_t *next = blk->next;
        free(blk);
        blk = next;
    }
    a->head->next = NULL;
    a->head->used = 0;
}

void *sb_arena_alloc(sb_arena_t *a, size_t size, size_t align) {
    if (align == 0) {
        align = sizeof(void *);
    }
    if (size == 0) {
        size = 1;
    }
    sb_arena_block_t *blk = a->head;
    if (blk) {
        size_t aligned = (blk->used + (align - 1)) & ~(align - 1);
        if (aligned <= blk->cap && size <= blk->cap - aligned) {
            void *ptr = blk->data + aligned;
            blk->used = aligned + size;
            return ptr;
        }
    }

    size_t cap = a->default_block_size;
    size_t min_cap = size + align;
    if (cap < min_cap) {
        cap = min_cap;
    }
    if (cap > SIZE_MAX - sizeof(sb_arena_block_t)) {
        return NULL;
    }
    sb_arena_block_t *nb = malloc(sizeof(sb_arena_block_t) + cap);
    if (!nb) {
        return NULL;
    }
    nb->next = a->head;
    nb->cap = cap;
    size_t aligned = (align - 1) & ~(align - 1);
    nb->used = aligned + size;
    a->head = nb;
    return nb->data + aligned;
}

char *sb_arena_strndup(sb_arena_t *a, const char *s, size_t len) {
    char *out = sb_arena_alloc(a, len + 1, 1);
    if (!out) {
        return NULL;
    }
    if (len > 0) {
        memcpy(out, s, len);
    }
    out[len] = '\0';
    return out;
}

/* ---- Allocator & Clock ---- */

void sb_configure_allocator(void) {
#if defined(__GLIBC__)
    (void)mallopt(M_ARENA_MAX, 1);
    (void)mallopt(M_MMAP_THRESHOLD, 16384);
    (void)mallopt(M_TRIM_THRESHOLD, 32768);
#endif
}

void sb_trim_heap(void) {
#if defined(__GLIBC__)
    (void)malloc_trim(0);
#endif
}

uint64_t sb_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

uint64_t sb_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}
