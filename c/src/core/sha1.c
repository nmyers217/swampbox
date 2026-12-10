#include "core/sha1.h"

#include <string.h>

static inline uint32_t rol32(uint32_t v, unsigned n) {
    return (v << n) | (v >> (32U - n));
}

static inline uint32_t load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static void sha1_block(uint32_t state[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = load_be32(block + (size_t)i * 4);
    }
    for (int i = 16; i < 80; i++) {
        w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999U;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1U;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCU;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6U;
        }
        uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = tmp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

void sb_hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char lut[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2]     = lut[in[i] >> 4];
        out[i * 2 + 1] = lut[in[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

void sb_sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t state[5] = {
        0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U
    };

    size_t offset = 0;
    while (len - offset >= 64) {
        sha1_block(state, data + offset);
        offset += 64;
    }

    uint8_t tail[128];
    size_t rem = len - offset;
    memset(tail, 0, sizeof(tail));
    if (rem > 0) {
        memcpy(tail, data + offset, rem);
    }
    tail[rem] = 0x80;
    size_t total_tail = (rem < 56) ? 64 : 128;

    uint64_t bit_len = (uint64_t)len * 8ULL;
    for (int i = 0; i < 8; i++) {
        tail[total_tail - 1 - (size_t)i] = (uint8_t)(bit_len >> (i * 8));
    }

    sha1_block(state, tail);
    if (total_tail == 128) {
        sha1_block(state, tail + 64);
    }

    for (int i = 0; i < 5; i++) {
        out[i * 4 + 0] = (uint8_t)(state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(state[i]);
    }
}

void sb_sha1_hex(const uint8_t *data, size_t len, char out_hex[41]) {
    uint8_t digest[20];
    sb_sha1(data, len, digest);
    sb_hex_encode(digest, 20, out_hex);
}
