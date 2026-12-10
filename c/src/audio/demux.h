#ifndef SB_AUDIO_DEMUX_H
#define SB_AUDIO_DEMUX_H

#include "audio/source.h"
#include "core/buf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    SB_CODEC_OPUS = 1,
    SB_CODEC_AAC  = 2
} sb_codec_kind_t;

typedef struct {
    sb_codec_kind_t codec;
    uint16_t opus_pre_skip;
    uint8_t aac_asc[64];
    size_t aac_asc_len;
    uint32_t sample_rate;
    double duration_secs;
} sb_stream_info_t;

typedef struct sb_demux sb_demux_t;

/* Takes ownership of src (even on failure, src is closed). */
sb_demux_t *sb_demux_open(sb_source_t *src, sb_track_err_t *err);
void sb_demux_free(sb_demux_t *d);

const sb_stream_info_t *sb_demux_info(const sb_demux_t *d);

/* Read next audio packet into out_pkt. Returns 1 if packet ready, 0 on clean EOF, -1 on error. */
int sb_demux_next_packet(sb_demux_t *d, sb_buf_t *out_pkt, sb_track_err_t *err);

/* Seek to target seconds. Writes actual landed seconds to *out_actual. */
bool sb_demux_seek(sb_demux_t *d, double secs, double *out_actual, sb_track_err_t *err);

#endif /* SB_AUDIO_DEMUX_H */
