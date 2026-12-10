#include "audio/ring.h"

#include <stdlib.h>
#include <string.h>

bool sb_ring_init(sb_ring_t *r, size_t capacity_pow2) {
    memset(r, 0, sizeof(*r));
    if (capacity_pow2 < 2 || (capacity_pow2 & (capacity_pow2 - 1)) != 0) {
        return false;
    }
    r->buf = calloc(capacity_pow2, sizeof(float));
    if (!r->buf) return false;
    r->cap = capacity_pow2;
    r->mask = capacity_pow2 - 1;
    atomic_init(&r->head, 0);
    atomic_init(&r->tail, 0);
    return true;
}

void sb_ring_free(sb_ring_t *r) {
    if (!r) return;
    free(r->buf);
    memset(r, 0, sizeof(*r));
}

size_t sb_ring_avail_read(const sb_ring_t *r) {
    size_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    size_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    return h - t;
}

size_t sb_ring_avail_write(const sb_ring_t *r) {
    size_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    size_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    return r->cap - (h - t);
}

size_t sb_ring_push(sb_ring_t *r, const float *src, size_t count) {
    if (!r || !r->buf || !src || count == 0) return 0;
    size_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    size_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    size_t space = r->cap - (h - t);
    size_t n = count < space ? count : space;
    if (n == 0) return 0;

    size_t idx = h & r->mask;
    size_t first = r->cap - idx;
    if (first > n) first = n;
    memcpy(r->buf + idx, src, first * sizeof(float));
    if (n > first) {
        memcpy(r->buf, src + first, (n - first) * sizeof(float));
    }
    atomic_store_explicit(&r->head, h + n, memory_order_release);
    return n;
}

size_t sb_ring_push_stereo_mono(sb_ring_t *r, const float *interleaved,
                                size_t sample_count, float scale) {
    if (!r || !r->buf || !interleaved || sample_count < 2) return 0;
    size_t frames = sample_count / 2;
    size_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    size_t t = atomic_load_explicit(&r->tail, memory_order_acquire);
    size_t space = r->cap - (h - t);
    size_t n = frames < space ? frames : space;
    if (n == 0) return 0;

    float half_scale = 0.5f * scale;
    for (size_t i = 0; i < n; i++) {
        float mono = (interleaved[i * 2] + interleaved[i * 2 + 1]) * half_scale;
        r->buf[(h + i) & r->mask] = mono;
    }
    atomic_store_explicit(&r->head, h + n, memory_order_release);
    return n;
}

size_t sb_ring_pop(sb_ring_t *r, float *dst, size_t count) {
    if (!r || !r->buf || !dst || count == 0) return 0;
    size_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    size_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
    size_t avail = h - t;
    size_t n = count < avail ? count : avail;
    if (n == 0) return 0;

    size_t idx = t & r->mask;
    size_t first = r->cap - idx;
    if (first > n) first = n;
    memcpy(dst, r->buf + idx, first * sizeof(float));
    if (n > first) {
        memcpy(dst + first, r->buf, (n - first) * sizeof(float));
    }
    atomic_store_explicit(&r->tail, t + n, memory_order_release);
    return n;
}

void sb_ring_clear(sb_ring_t *r) {
    if (!r) return;
    size_t h = atomic_load_explicit(&r->head, memory_order_acquire);
    atomic_store_explicit(&r->tail, h, memory_order_release);
}
