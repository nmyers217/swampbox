#ifndef SB_AUDIO_SOURCE_H
#define SB_AUDIO_SOURCE_H

#include "net/http.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SB_TRACK_OK = 0,
    SB_TRACK_EOF,
    SB_TRACK_CANCELLED,
    SB_TRACK_EXPIRED,
    SB_TRACK_FAILED
} sb_track_err_kind_t;

typedef struct {
    sb_track_err_kind_t kind;
    char message[256];
} sb_track_err_t;

void sb_track_err_clear(sb_track_err_t *e);
void sb_track_err_set(sb_track_err_t *e, sb_track_err_kind_t kind, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Ref-counted thread-safe cancellation token. */
typedef struct sb_cancel_tok sb_cancel_tok_t;

sb_cancel_tok_t *sb_cancel_new(void);
sb_cancel_tok_t *sb_cancel_ref(sb_cancel_tok_t *tok);
void sb_cancel_unref(sb_cancel_tok_t *tok);
void sb_cancel_trigger(sb_cancel_tok_t *tok);
bool sb_cancel_is_set(const sb_cancel_tok_t *tok);

/* Abstract seekable byte source for WebM/MP4 demuxers. */
typedef struct sb_source sb_source_t;

typedef enum {
    SB_SEEK_SET = 0,
    SB_SEEK_CUR = 1,
    SB_SEEK_END = 2
} sb_seek_whence_t;

struct sb_source {
    /* Read up to len bytes. Returns bytes read (>0), 0 on clean EOF, -1 on error (sets err). */
    ssize_t (*read_fn)(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err);
    bool (*seek_fn)(sb_source_t *s, int64_t offset, sb_seek_whence_t whence,
                    uint64_t *new_pos, sb_track_err_t *err);
    uint64_t (*pos_fn)(sb_source_t *s);
    void (*close_fn)(sb_source_t *s);
};

sb_source_t *sb_source_open_mem(const uint8_t *data, size_t len);
sb_source_t *sb_source_open_file(const char *path, sb_track_err_t *err);
sb_source_t *sb_source_open_http(sb_http_t *http, const char *url, const char *user_agent,
                                 sb_cancel_tok_t *cancel, sb_track_err_t *err);

void sb_source_close(sb_source_t *s);
ssize_t sb_source_read(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err);
bool sb_source_read_exact(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err);
/* Returns 1 if full len read, 0 on clean EOF at byte 0, -1 on error/truncated read. */
int sb_source_read_exact_opt(sb_source_t *s, uint8_t *dst, size_t len, sb_track_err_t *err);
bool sb_source_seek(sb_source_t *s, uint64_t abs_pos, sb_track_err_t *err);
bool sb_source_seek_end(sb_source_t *s, int64_t rel, uint64_t *out_pos, sb_track_err_t *err);
uint64_t sb_source_pos(sb_source_t *s);

#endif /* SB_AUDIO_SOURCE_H */
