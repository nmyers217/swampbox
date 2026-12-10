#ifndef SB_AUDIO_RING_H
#define SB_AUDIO_RING_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Lock-free Single-Producer Single-Consumer float ring buffer (power-of-two capacity). */
typedef struct {
    float *buf;
    size_t cap;
    size_t mask;
    _Atomic size_t head;
    _Atomic size_t tail;
} sb_ring_t;

bool sb_ring_init(sb_ring_t *r, size_t capacity_pow2);
void sb_ring_free(sb_ring_t *r);

size_t sb_ring_avail_read(const sb_ring_t *r);
size_t sb_ring_avail_write(const sb_ring_t *r);

/* Push up to count floats from src. Returns actual count pushed. */
size_t sb_ring_push(sb_ring_t *r, const float *src, size_t count);

/* Push stereo interleaved frames downmixed to mono (scaled by scale) for visualizer tap. */
size_t sb_ring_push_stereo_mono(sb_ring_t *r, const float *interleaved, size_t sample_count, float scale);

/* Pop up to count floats into dst. Returns actual count popped. */
size_t sb_ring_pop(sb_ring_t *r, float *dst, size_t count);

/* Reset read pointer to head (call when paused/quiesced). */
void sb_ring_clear(sb_ring_t *r);

#endif /* SB_AUDIO_RING_H */
