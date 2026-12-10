#ifndef SB_CORE_BUF_H
#define SB_CORE_BUF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bounds-checked non-owning byte slice for all untrusted parsers. */
typedef struct {
    const uint8_t *ptr;
    size_t len;
    size_t pos;
} sb_slice_t;

static inline sb_slice_t sb_slice_from(const void *data, size_t len) {
    sb_slice_t s = { (const uint8_t *)data, len, 0 };
    return s;
}

static inline size_t sb_slice_rem(const sb_slice_t *s) {
    return (s->pos <= s->len) ? (s->len - s->pos) : 0;
}

static inline bool sb_slice_eof(const sb_slice_t *s) {
    return s->pos >= s->len;
}

static inline bool sb_slice_peek(const sb_slice_t *s, uint8_t *out) {
    if (s->pos >= s->len) return false;
    *out = s->ptr[s->pos];
    return true;
}

static inline bool sb_slice_get_u8(sb_slice_t *s, uint8_t *out) {
    if (s->pos >= s->len) return false;
    *out = s->ptr[s->pos++];
    return true;
}

static inline bool sb_slice_skip(sb_slice_t *s, size_t n) {
    if (n > sb_slice_rem(s)) return false;
    s->pos += n;
    return true;
}

static inline bool sb_slice_take(sb_slice_t *s, size_t n, const uint8_t **out) {
    if (n > sb_slice_rem(s)) return false;
    *out = s->ptr + s->pos;
    s->pos += n;
    return true;
}

/* Growable NUL-terminated byte buffer. Always keeps data[len] == '\0' when data != NULL. */
typedef struct {
    char *data;
    size_t len;
    size_t cap;
} sb_buf_t;

void sb_buf_init(sb_buf_t *b);
void sb_buf_free(sb_buf_t *b);
void sb_buf_clear(sb_buf_t *b);
bool sb_buf_reserve(sb_buf_t *b, size_t extra);
bool sb_buf_append(sb_buf_t *b, const void *src, size_t n);
bool sb_buf_append_str(sb_buf_t *b, const char *s);
bool sb_buf_append_ch(sb_buf_t *b, char c);
bool sb_buf_appendf(sb_buf_t *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
char *sb_buf_detach(sb_buf_t *b, size_t *out_len);

/* Chunked bump arena for fast, leak-free temporary ASTs/DOMs (e.g. JSON parse trees). */
typedef struct sb_arena_block sb_arena_block_t;

typedef struct {
    sb_arena_block_t *head;
    size_t default_block_size;
} sb_arena_t;

void sb_arena_init(sb_arena_t *a, size_t block_size);
void sb_arena_free(sb_arena_t *a);
void sb_arena_reset(sb_arena_t *a);
void *sb_arena_alloc(sb_arena_t *a, size_t size, size_t align);
char *sb_arena_strndup(sb_arena_t *a, const char *s, size_t len);

/* Runtime memory & clock utilities. */
void sb_configure_allocator(void);
void sb_trim_heap(void);
uint64_t sb_now_ms(void);
uint64_t sb_monotonic_ms(void);

#endif /* SB_CORE_BUF_H */
