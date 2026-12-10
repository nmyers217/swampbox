#ifndef SB_CORE_SHA1_H
#define SB_CORE_SHA1_H

#include <stddef.h>
#include <stdint.h>

void sb_hex_encode(const uint8_t *in, size_t len, char *out);
void sb_sha1(const uint8_t *data, size_t len, uint8_t out[20]);
/* Writes 40 lowercase hex chars + NUL into out_hex[41]. */
void sb_sha1_hex(const uint8_t *data, size_t len, char out_hex[41]);

#endif /* SB_CORE_SHA1_H */
