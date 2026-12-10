#ifndef GLINT_AAC_H
#define GLINT_AAC_H

#include <stddef.h>
#include <stdint.h>

/* Pure-C11 port of glint AAC-LC decoder (MIT License, clean-room ISO/IEC 14496-3).
 * Decodes raw AAC-LC frames (MP4/M4A) into interleaved float32 PCM (+/-1.0), 1024 frames/ch. */

typedef struct glint_aac_dec glint_aac_dec_t;

glint_aac_dec_t *glint_aac_new(void);
void glint_aac_free(glint_aac_dec_t *d);
void glint_aac_reset(glint_aac_dec_t *d);

/* Map sample rate (Hz) to ISO 14496-3 sr_index (0..11), or -1 if unsupported. */
int glint_aac_sr_index(uint32_t sample_rate);

/* Decode one raw AAC-LC frame (MP4 payload, no ADTS header).
 * Writes 1024 * channels interleaved floats to out_pcm (must hold >= 2048 floats).
 * Returns 1024 on success, or negative on error. */
int glint_aac_decode_raw(glint_aac_dec_t *d, const uint8_t *raw, size_t raw_len,
                         int sr_index, int channels, float *out_pcm);

#endif /* GLINT_AAC_H */
