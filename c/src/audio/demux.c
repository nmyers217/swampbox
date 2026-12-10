#include "audio/demux.h"

#include <stdlib.h>
#include <string.h>

/* ---------- Big-endian helpers ---------- */

static uint16_t be_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t be_u64(const uint8_t *p) {
    return ((uint64_t)be_u32(p) << 32) | (uint64_t)be_u32(p + 4);
}

static uint64_t read_be_uint(const uint8_t *buf, size_t len) {
    uint64_t v = 0;
    size_t n = len < 8 ? len : 8;
    for (size_t i = 0; i < n; i++) v = (v << 8) | buf[i];
    return v;
}

static bool read_be_float(const uint8_t *buf, size_t len, double *out) {
    if (len == 4) {
        uint32_t u = be_u32(buf);
        float f = 0.0f;
        memcpy(&f, &u, 4);
        *out = (double)f;
        return true;
    }
    if (len == 8) {
        uint64_t u = be_u64(buf);
        double d = 0.0;
        memcpy(&d, &u, 8);
        *out = d;
        return true;
    }
    return false;
}

static unsigned clz_u8(uint8_t b) {
    if (b == 0) return 8;
    unsigned n = 0;
    while ((b & 0x80U) == 0) { n++; b <<= 1; }
    return n;
}

static bool read_alloc_exact(sb_source_t *src, uint64_t sz, size_t limit,
                             uint8_t **out_buf, size_t *out_len, sb_track_err_t *err) {
    if (sz > limit) {
        sb_track_err_set(err, SB_TRACK_FAILED, "container element exceeds limit (%llu > %zu)",
                         (unsigned long long)sz, limit);
        return false;
    }
    size_t len = (size_t)sz;
    uint8_t *buf = malloc(len > 0 ? len : 1);
    if (!buf) {
        sb_track_err_set(err, SB_TRACK_FAILED, "OOM");
        return false;
    }
    if (len > 0 && !sb_source_read_exact(src, buf, len, err)) {
        free(buf);
        return false;
    }
    *out_buf = buf;
    *out_len = len;
    return true;
}

/* =========================================================================
 * WebM / Matroska (EBML) Demuxer
 * ========================================================================= */

#define ID_EBML             0x1A45DFA3U
#define ID_SEGMENT          0x18538067U
#define ID_SEEK_HEAD        0x114D9B74U
#define ID_SEEK             0x4DBBU
#define ID_SEEK_ID          0x53ABU
#define ID_SEEK_POS         0x53ACU
#define ID_INFO             0x1549A966U
#define ID_TIMECODE_SCALE   0x002AD7B1U
#define ID_DURATION         0x4489U
#define ID_TRACKS           0x1654AE6BU
#define ID_TRACK_ENTRY      0xAEU
#define ID_TRACK_NUMBER     0xD7U
#define ID_TRACK_TYPE       0x83U
#define ID_CODEC_ID         0x86U
#define ID_CODEC_PRIVATE    0x63A2U
#define ID_CODEC_DELAY      0x56AAU
#define ID_AUDIO            0xE1U
#define ID_SAMPLING_FREQ    0xB5U
#define ID_CUES             0x1C53BB6BU
#define ID_CUE_POINT        0xBBU
#define ID_CUE_TIME         0xB3U
#define ID_CUE_TRACK_POS    0xB7U
#define ID_CUE_CLUSTER_POS  0xF1U
#define ID_CLUSTER          0x1F43B675U
#define ID_CLUSTER_TIMECODE 0xE7U
#define ID_SIMPLE_BLOCK     0xA3U
#define ID_BLOCK_GROUP      0xA0U
#define ID_BLOCK            0xA1U

typedef struct {
    uint64_t time_ticks;
    uint64_t cluster_pos;
} webm_cue_t;

typedef struct pending_frame {
    uint8_t *data;
    size_t len;
    uint64_t ts_ticks;
    struct pending_frame *next;
} pending_frame_t;

typedef struct {
    uint64_t track_number;
    uint64_t timecode_scale_ns;
    uint64_t segment_data_start;
    bool has_segment_end;
    uint64_t segment_end;
    uint64_t first_cluster_pos;
    bool has_cues_offset;
    uint64_t cues_offset;
    bool cues_loaded;
    webm_cue_t *cues;
    size_t cue_count;

    bool has_cluster_end;
    uint64_t cluster_end;
    uint64_t cluster_timecode;
    uint64_t last_block_ticks;

    pending_frame_t *pf_head;
    pending_frame_t *pf_tail;
} webm_state_t;

static void webm_clear_frames(webm_state_t *w) {
    while (w->pf_head) {
        pending_frame_t *n = w->pf_head;
        w->pf_head = n->next;
        free(n->data);
        free(n);
    }
    w->pf_tail = NULL;
}

static bool webm_push_frame(webm_state_t *w, const uint8_t *data, size_t len, uint64_t ts) {
    pending_frame_t *f = calloc(1, sizeof(*f));
    if (!f) return false;
    if (len > 0) {
        f->data = malloc(len);
        if (!f->data) { free(f); return false; }
        memcpy(f->data, data, len);
    }
    f->len = len;
    f->ts_ticks = ts;
    if (w->pf_tail) w->pf_tail->next = f;
    else w->pf_head = f;
    w->pf_tail = f;
    return true;
}

static bool webm_push_front_frame(webm_state_t *w, const uint8_t *data, size_t len, uint64_t ts) {
    pending_frame_t *f = calloc(1, sizeof(*f));
    if (!f) return false;
    if (len > 0) {
        f->data = malloc(len);
        if (!f->data) { free(f); return false; }
        memcpy(f->data, data, len);
    }
    f->len = len;
    f->ts_ticks = ts;
    f->next = w->pf_head;
    w->pf_head = f;
    if (!w->pf_tail) w->pf_tail = f;
    return true;
}

/* Read EBML element header. Returns 1 on header, 0 on clean EOF, -1 on error. */
static int read_ebml_header(sb_source_t *src, uint32_t *out_id,
                            bool *has_size, uint64_t *out_size, sb_track_err_t *err) {
    uint8_t first = 0;
    int r = sb_source_read_exact_opt(src, &first, 1, err);
    if (r <= 0) {
        if (r < 0 && (err->kind == SB_TRACK_EOF || err->kind == SB_TRACK_CANCELLED)) {
            if (err->kind == SB_TRACK_EOF) return 0;
        }
        return r;
    }
    unsigned id_len = clz_u8(first) + 1;
    if (id_len > 4) {
        sb_track_err_set(err, SB_TRACK_FAILED, "invalid EBML ID VINT");
        return -1;
    }
    uint32_t id = first;
    if (id_len > 1) {
        uint8_t rest[3];
        if (!sb_source_read_exact(src, rest, id_len - 1, err)) return -1;
        for (unsigned i = 0; i < id_len - 1; i++) id = (id << 8) | rest[i];
    }

    uint8_t sz_first = 0;
    if (!sb_source_read_exact(src, &sz_first, 1, err)) return -1;
    unsigned sz_len = clz_u8(sz_first) + 1;
    if (sz_len > 8) {
        sb_track_err_set(err, SB_TRACK_FAILED, "invalid EBML size VINT");
        return -1;
    }
    uint8_t mask = (sz_len == 8) ? 0 : (uint8_t)((1U << (8 - sz_len)) - 1);
    uint64_t sz = sz_first & mask;
    uint64_t all_ones = mask;
    if (sz_len > 1) {
        uint8_t rest[7];
        if (!sb_source_read_exact(src, rest, sz_len - 1, err)) return -1;
        for (unsigned i = 0; i < sz_len - 1; i++) {
            sz = (sz << 8) | rest[i];
            all_ones = (all_ones << 8) | 0xFFU;
        }
    }

    *out_id = id;
    *has_size = (sz != all_ones);
    *out_size = sz;
    return 1;
}

static bool parse_vint_size(const uint8_t *buf, size_t len, uint64_t *out_val, size_t *out_used) {
    if (len == 0) return false;
    unsigned vlen = clz_u8(buf[0]) + 1;
    if (vlen > 8 || len < vlen) return false;
    uint8_t mask = (vlen == 8) ? 0 : (uint8_t)((1U << (8 - vlen)) - 1);
    uint64_t val = buf[0] & mask;
    for (unsigned i = 1; i < vlen; i++) val = (val << 8) | buf[i];
    *out_val = val;
    *out_used = vlen;
    return true;
}

static bool parse_vint_signed(const uint8_t *buf, size_t len, int64_t *out_val, size_t *out_used) {
    uint64_t raw = 0;
    size_t vlen = 0;
    if (!parse_vint_size(buf, len, &raw, &vlen)) return false;
    int64_t bias = ((int64_t)1 << (7 * vlen - 1)) - 1;
    *out_val = (int64_t)raw - bias;
    *out_used = vlen;
    return true;
}

static bool parse_ebml_slice(sb_slice_t *s, uint32_t *out_id,
                             const uint8_t **out_data, size_t *out_len) {
    if (sb_slice_eof(s)) return false;
    uint8_t first = 0;
    if (!sb_slice_peek(s, &first)) return false;
    unsigned id_len = clz_u8(first) + 1;
    if (id_len > 4) return false;
    const uint8_t *id_bytes = NULL;
    if (!sb_slice_take(s, id_len, &id_bytes)) return false;
    uint32_t id = 0;
    for (unsigned i = 0; i < id_len; i++) id = (id << 8) | id_bytes[i];

    uint64_t sz = 0;
    size_t sz_len = 0;
    if (!parse_vint_size(s->ptr + s->pos, sb_slice_rem(s), &sz, &sz_len)) return false;
    if (!sb_slice_skip(s, sz_len)) return false;
    if (sz > sb_slice_rem(s)) return false;
    const uint8_t *data = NULL;
    if (!sb_slice_take(s, (size_t)sz, &data)) return false;

    *out_id = id;
    *out_data = data;
    *out_len = (size_t)sz;
    return true;
}

static bool parse_seek_head_for_cues(const uint8_t *buf, size_t len, uint64_t *out_pos) {
    sb_slice_t s = sb_slice_from(buf, len);
    uint32_t eid = 0;
    const uint8_t *edata = NULL;
    size_t elen = 0;
    while (parse_ebml_slice(&s, &eid, &edata, &elen)) {
        if (eid != ID_SEEK) continue;
        sb_slice_t sub = sb_slice_from(edata, elen);
        uint32_t sid = 0;
        const uint8_t *sdata = NULL;
        size_t slen = 0;
        bool has_id = false, has_pos = false;
        uint32_t seek_id = 0;
        uint64_t seek_pos = 0;
        while (parse_ebml_slice(&sub, &sid, &sdata, &slen)) {
            if (sid == ID_SEEK_ID) { seek_id = (uint32_t)read_be_uint(sdata, slen); has_id = true; }
            else if (sid == ID_SEEK_POS) { seek_pos = read_be_uint(sdata, slen); has_pos = true; }
        }
        if (has_id && has_pos && seek_id == ID_CUES) {
            *out_pos = seek_pos;
            return true;
        }
    }
    return false;
}

static void parse_webm_info(const uint8_t *buf, size_t len,
                            uint64_t *tc_scale, bool *has_dur, double *dur_ticks) {
    sb_slice_t s = sb_slice_from(buf, len);
    uint32_t eid = 0;
    const uint8_t *edata = NULL;
    size_t elen = 0;
    while (parse_ebml_slice(&s, &eid, &edata, &elen)) {
        if (eid == ID_TIMECODE_SCALE) {
            uint64_t v = read_be_uint(edata, elen);
            if (v > 0) *tc_scale = v;
        } else if (eid == ID_DURATION) {
            double d = 0.0;
            if (read_be_float(edata, elen, &d)) { *has_dur = true; *dur_ticks = d; }
        }
    }
}

static void parse_webm_tracks(const uint8_t *buf, size_t len,
                              bool *found, uint64_t *out_tnum, sb_stream_info_t *info) {
    sb_slice_t s = sb_slice_from(buf, len);
    uint32_t eid = 0;
    const uint8_t *edata = NULL;
    size_t elen = 0;
    while (parse_ebml_slice(&s, &eid, &edata, &elen)) {
        if (eid != ID_TRACK_ENTRY) continue;
        sb_slice_t ts = sb_slice_from(edata, elen);
        uint32_t fid = 0;
        const uint8_t *fdata = NULL;
        size_t flen = 0;
        bool has_num = false;
        uint64_t tnum = 0, ttype = 0, codec_delay_ns = 0;
        char codec_id[32] = { 0 };
        const uint8_t *cpriv = NULL;
        size_t cpriv_len = 0;
        uint32_t sr = 48000;

        while (parse_ebml_slice(&ts, &fid, &fdata, &flen)) {
            if (fid == ID_TRACK_NUMBER) { tnum = read_be_uint(fdata, flen); has_num = true; }
            else if (fid == ID_TRACK_TYPE) { ttype = read_be_uint(fdata, flen); }
            else if (fid == ID_CODEC_ID) {
                size_t c = flen < sizeof(codec_id) - 1 ? flen : sizeof(codec_id) - 1;
                memcpy(codec_id, fdata, c);
                codec_id[c] = '\0';
            } else if (fid == ID_CODEC_PRIVATE) {
                cpriv = fdata;
                cpriv_len = flen;
            } else if (fid == ID_CODEC_DELAY) {
                codec_delay_ns = read_be_uint(fdata, flen);
            } else if (fid == ID_AUDIO) {
                sb_slice_t as = sb_slice_from(fdata, flen);
                uint32_t aid = 0;
                const uint8_t *adata = NULL;
                size_t alen = 0;
                while (parse_ebml_slice(&as, &aid, &adata, &alen)) {
                    double f = 0.0;
                    if (aid == ID_SAMPLING_FREQ && read_be_float(adata, alen, &f) && f > 0.0) {
                        sr = (uint32_t)(f + 0.5);
                    }
                }
            }
        }

        if (!has_num) continue;
        if (ttype != 2 && strncmp(codec_id, "A_", 2) != 0) continue;

        if (strcmp(codec_id, "A_OPUS") == 0) {
            info->codec = SB_CODEC_OPUS;
            if (cpriv && cpriv_len >= 12 && memcmp(cpriv, "OpusHead", 8) == 0) {
                info->opus_pre_skip = (uint16_t)((uint16_t)cpriv[10] | ((uint16_t)cpriv[11] << 8));
            } else {
                info->opus_pre_skip = (uint16_t)((codec_delay_ns * 48ULL) / 1000000ULL);
            }
            info->sample_rate = 48000;
            *out_tnum = tnum;
            *found = true;
            return;
        }
        if (strcmp(codec_id, "A_AAC") == 0) {
            info->codec = SB_CODEC_AAC;
            size_t cl = cpriv_len < sizeof(info->aac_asc) ? cpriv_len : sizeof(info->aac_asc);
            if (cpriv && cl > 0) memcpy(info->aac_asc, cpriv, cl);
            info->aac_asc_len = cl;
            info->sample_rate = sr > 0 ? sr : 44100;
            *out_tnum = tnum;
            *found = true;
            return;
        }
    }
}

static int cue_cmp(const void *a, const void *b) {
    const webm_cue_t *ca = (const webm_cue_t *)a;
    const webm_cue_t *cb = (const webm_cue_t *)b;
    if (ca->time_ticks < cb->time_ticks) return -1;
    if (ca->time_ticks > cb->time_ticks) return 1;
    return 0;
}

static void parse_webm_cues(const uint8_t *buf, size_t len, webm_cue_t **out_cues, size_t *out_cnt) {
    sb_slice_t s = sb_slice_from(buf, len);
    webm_cue_t *arr = NULL;
    size_t cnt = 0, cap = 0;

    uint32_t eid = 0;
    const uint8_t *edata = NULL;
    size_t elen = 0;
    while (parse_ebml_slice(&s, &eid, &edata, &elen)) {
        if (eid != ID_CUE_POINT) continue;
        sb_slice_t cs = sb_slice_from(edata, elen);
        uint32_t cid = 0;
        const uint8_t *cdata = NULL;
        size_t clen = 0;
        bool has_t = false, has_p = false;
        uint64_t t = 0, pos = 0;
        while (parse_ebml_slice(&cs, &cid, &cdata, &clen)) {
            if (cid == ID_CUE_TIME) { t = read_be_uint(cdata, clen); has_t = true; }
            else if (cid == ID_CUE_TRACK_POS) {
                sb_slice_t ps = sb_slice_from(cdata, clen);
                uint32_t pid = 0;
                const uint8_t *pdata = NULL;
                size_t plen = 0;
                while (parse_ebml_slice(&ps, &pid, &pdata, &plen)) {
                    if (pid == ID_CUE_CLUSTER_POS) { pos = read_be_uint(pdata, plen); has_p = true; }
                }
            }
        }
        if (has_t && has_p) {
            if (cnt == cap) {
                size_t nc = cap ? cap * 2 : 64;
                webm_cue_t *p = realloc(arr, nc * sizeof(*p));
                if (!p) break;
                arr = p;
                cap = nc;
            }
            arr[cnt].time_ticks = t;
            arr[cnt].cluster_pos = pos;
            cnt++;
        }
    }
    if (cnt > 1) qsort(arr, cnt, sizeof(*arr), cue_cmp);
    *out_cues = arr;
    *out_cnt = cnt;
}

static bool webm_push_block_frames(webm_state_t *w, const uint8_t *block, size_t len,
                                   sb_track_err_t *err) {
    uint64_t trk = 0;
    size_t used = 0;
    if (!parse_vint_size(block, len, &trk, &used)) return true;
    if (trk != w->track_number || len < used + 3) return true;

    int16_t rel_ts = (int16_t)be_u16(block + used);
    int64_t sum = (int64_t)w->cluster_timecode + (int64_t)rel_ts;
    uint64_t block_ts = sum > 0 ? (uint64_t)sum : 0;
    uint8_t flags = block[used + 2];
    uint8_t lacing = (flags >> 1) & 0x03U;
    const uint8_t *payload = block + used + 3;
    size_t plen = len - (used + 3);
    if (plen == 0) return true;

    if (lacing == 0) {
        return webm_push_frame(w, payload, plen, block_ts);
    }

    size_t count = (size_t)payload[0] + 1;
    if (lacing == 2) {
        /* Fixed-size lacing */
        size_t dlen = plen - 1;
        if (count > 0 && dlen % count == 0) {
            size_t sz = dlen / count;
            for (size_t i = 0; i < count; i++) {
                if (!webm_push_frame(w, payload + 1 + i * sz, sz, block_ts)) return false;
            }
        }
        return true;
    }

    size_t *sizes = calloc(count, sizeof(size_t));
    if (!sizes) return false;
    size_t pos = 1;

    if (lacing == 1) {
        /* Xiph lacing */
        for (size_t i = 0; i + 1 < count; i++) {
            size_t sz = 0;
            while (pos < plen) {
                uint8_t b = payload[pos++];
                sz += b;
                if (b != 255) break;
            }
            sizes[i] = sz;
        }
    } else if (lacing == 3) {
        /* EBML lacing */
        uint64_t first_sz = 0;
        size_t n = 0;
        if (!parse_vint_size(payload + pos, plen - pos, &first_sz, &n)) {
            free(sizes);
            sb_track_err_set(err, SB_TRACK_FAILED, "bad EBML lace size");
            return false;
        }
        pos += n;
        int64_t prev = (int64_t)first_sz;
        sizes[0] = (size_t)first_sz;
        for (size_t i = 1; i + 1 < count; i++) {
            int64_t delta = 0;
            size_t dn = 0;
            if (!parse_vint_signed(payload + pos, plen - pos, &delta, &dn)) {
                free(sizes);
                sb_track_err_set(err, SB_TRACK_FAILED, "bad EBML lace delta");
                return false;
            }
            pos += dn;
            prev += delta;
            if (prev < 0) {
                free(sizes);
                sb_track_err_set(err, SB_TRACK_FAILED, "negative EBML lace size");
                return false;
            }
            sizes[i] = (size_t)prev;
        }
    }

    size_t data_pos = pos;
    for (size_t i = 0; i + 1 < count; i++) {
        if (data_pos + sizes[i] > plen) {
            free(sizes);
            sb_track_err_set(err, SB_TRACK_FAILED, "truncated laced block");
            return false;
        }
        if (!webm_push_frame(w, payload + data_pos, sizes[i], block_ts)) {
            free(sizes);
            return false;
        }
        data_pos += sizes[i];
    }
    if (data_pos < plen) {
        if (!webm_push_frame(w, payload + data_pos, plen - data_pos, block_ts)) {
            free(sizes);
            return false;
        }
    }
    free(sizes);
    return true;
}

/* =========================================================================
 * MP4 / ISOBMFF Demuxer
 * ========================================================================= */

typedef struct {
    uint64_t offset;
    uint32_t size;
    uint64_t dts;
} mp4_sample_t;

typedef struct {
    uint64_t offset;
    double start_secs;
    double duration_secs;
} sidx_seg_t;

typedef struct {
    uint32_t track_id;
    uint32_t timescale;
    uint64_t duration_ticks;
    uint32_t default_sample_duration;
    uint32_t default_sample_size;

    bool fragmented;
    sidx_seg_t *sidx;
    size_t sidx_count;
    bool has_first_moof;
    uint64_t first_moof_offset;
    uint64_t next_box_offset;

    mp4_sample_t *samples;
    size_t sample_count;
    size_t sample_idx;
} mp4_state_t;

typedef struct {
    uint8_t btype[4];
    const uint8_t *body;
    size_t body_len;
} mp4_box_t;

static bool next_mp4_box(sb_slice_t *s, mp4_box_t *out) {
    if (sb_slice_rem(s) < 8) return false;
    const uint8_t *hdr = s->ptr + s->pos;
    uint32_t size32 = be_u32(hdr);
    memcpy(out->btype, hdr + 4, 4);
    uint64_t size = 0;
    size_t hdr_len = 8;
    if (size32 == 1) {
        if (sb_slice_rem(s) < 16) return false;
        size = be_u64(hdr + 8);
        hdr_len = 16;
    } else if (size32 == 0) {
        size = sb_slice_rem(s);
    } else {
        size = size32;
    }
    if (size < hdr_len || size > sb_slice_rem(s)) return false;
    out->body = s->ptr + s->pos + hdr_len;
    out->body_len = (size_t)size - hdr_len;
    s->pos += (size_t)size;
    return true;
}

static int read_mp4_box_header(sb_source_t *src, uint64_t box_start,
                               uint8_t btype[4], uint64_t *data_start,
                               uint64_t *box_end, sb_track_err_t *err) {
    uint8_t hdr[8];
    int r = sb_source_read_exact_opt(src, hdr, 8, err);
    if (r <= 0) {
        if (r < 0 && err->kind == SB_TRACK_EOF) return 0;
        return r;
    }
    uint32_t size32 = be_u32(hdr);
    memcpy(btype, hdr + 4, 4);
    uint64_t size = 0, hdr_len = 8;
    if (size32 == 1) {
        uint8_t ext[8];
        if (!sb_source_read_exact(src, ext, 8, err)) return -1;
        size = be_u64(ext);
        hdr_len = 16;
    } else if (size32 == 0) {
        return 0;
    } else {
        size = size32;
    }
    if (size < hdr_len) {
        sb_track_err_set(err, SB_TRACK_FAILED, "invalid MP4 box size");
        return -1;
    }
    *data_start = box_start + hdr_len;
    *box_end = box_start + size;
    return 1;
}

static void parse_esds_asc(const uint8_t *buf, size_t len, uint8_t out[64], size_t *out_len) {
    *out_len = 0;
    size_t pos = 0;
    while (pos < len) {
        uint8_t tag = buf[pos++];
        size_t dlen = 0;
        for (int i = 0; i < 4; i++) {
            if (pos >= len) return;
            uint8_t b = buf[pos++];
            dlen = (dlen << 7) | (size_t)(b & 0x7FU);
            if ((b & 0x80U) == 0) break;
        }
        if (pos + dlen > len) return;
        if (tag == 0x03) {
            if (dlen < 3) return;
            uint8_t flags = buf[pos + 2];
            size_t skip = 3;
            if (flags & 0x80U) skip += 2;
            if ((flags & 0x40U) && pos + skip < len) skip += 1 + buf[pos + skip];
            if (flags & 0x20U) skip += 2;
            if (skip > dlen) skip = dlen;
            pos += skip;
        } else if (tag == 0x04) {
            pos += (dlen < 13 ? dlen : 13);
        } else if (tag == 0x05) {
            size_t n = dlen < 64 ? dlen : 64;
            memcpy(out, buf + pos, n);
            *out_len = n;
            return;
        } else {
            pos += dlen;
        }
    }
}

typedef struct { uint32_t count; uint32_t delta; } stts_entry_t;
typedef struct { uint32_t first_chunk; uint32_t spc; } stsc_entry_t;

static void parse_mp4_stbl(const uint8_t *buf, size_t len,
                           bool *has_codec, sb_stream_info_t *info,
                           mp4_sample_t **out_samples, size_t *out_count) {
    stts_entry_t *stts = NULL; size_t stts_n = 0;
    stsc_entry_t *stsc = NULL; size_t stsc_n = 0;
    uint32_t stsz_default = 0; size_t stsz_count = 0;
    uint32_t *stsz_sizes = NULL; size_t stsz_sizes_n = 0;
    uint64_t *chunk_offs = NULL; size_t chunk_n = 0;

    sb_slice_t s = sb_slice_from(buf, len);
    mp4_box_t box;
    while (next_mp4_box(&s, &box)) {
        if (memcmp(box.btype, "stsd", 4) == 0 && box.body_len >= 8) {
            sb_slice_t es = sb_slice_from(box.body + 8, box.body_len - 8);
            mp4_box_t ent;
            while (next_mp4_box(&es, &ent)) {
                bool is_mp4a = (memcmp(ent.btype, "mp4a", 4) == 0);
                bool is_opus = (memcmp(ent.btype, "Opus", 4) == 0);
                if ((is_mp4a || is_opus) && ent.body_len >= 28) {
                    uint32_t sr = be_u16(ent.body + 24);
                    if (sr > 0) info->sample_rate = sr;
                    sb_slice_t sub = sb_slice_from(ent.body + 28, ent.body_len - 28);
                    mp4_box_t sb;
                    if (is_opus) {
                        info->codec = SB_CODEC_OPUS;
                        info->opus_pre_skip = 312;
                        while (next_mp4_box(&sub, &sb)) {
                            if (memcmp(sb.btype, "dOps", 4) == 0 && sb.body_len >= 4) {
                                info->opus_pre_skip = be_u16(sb.body + 2);
                            }
                        }
                        *has_codec = true;
                    } else {
                        info->codec = SB_CODEC_AAC;
                        info->aac_asc_len = 0;
                        while (next_mp4_box(&sub, &sb)) {
                            if (memcmp(sb.btype, "esds", 4) == 0 && sb.body_len > 4) {
                                parse_esds_asc(sb.body + 4, sb.body_len - 4,
                                               info->aac_asc, &info->aac_asc_len);
                            }
                        }
                        *has_codec = true;
                    }
                }
            }
        } else if (memcmp(box.btype, "stts", 4) == 0 && box.body_len >= 8) {
            size_t cnt = be_u32(box.body + 4);
            size_t max_c = (box.body_len - 8) / 8;
            if (cnt > max_c) cnt = max_c;
            free(stts);
            stts = calloc(cnt > 0 ? cnt : 1, sizeof(*stts));
            if (stts) {
                for (size_t i = 0; i < cnt; i++) {
                    stts[i].count = be_u32(box.body + 8 + i * 8);
                    stts[i].delta = be_u32(box.body + 12 + i * 8);
                }
                stts_n = cnt;
            }
        } else if (memcmp(box.btype, "stsc", 4) == 0 && box.body_len >= 8) {
            size_t cnt = be_u32(box.body + 4);
            size_t max_c = (box.body_len - 8) / 12;
            if (cnt > max_c) cnt = max_c;
            free(stsc);
            stsc = calloc(cnt > 0 ? cnt : 1, sizeof(*stsc));
            if (stsc) {
                for (size_t i = 0; i < cnt; i++) {
                    stsc[i].first_chunk = be_u32(box.body + 8 + i * 12);
                    stsc[i].spc = be_u32(box.body + 12 + i * 12);
                }
                stsc_n = cnt;
            }
        } else if (memcmp(box.btype, "stsz", 4) == 0 && box.body_len >= 12) {
            stsz_default = be_u32(box.body + 4);
            stsz_count = be_u32(box.body + 8);
            if (stsz_default == 0) {
                size_t max_c = (box.body_len - 12) / 4;
                size_t cnt = stsz_count < max_c ? stsz_count : max_c;
                if (cnt > 262144) cnt = 262144;
                free(stsz_sizes);
                stsz_sizes = calloc(cnt > 0 ? cnt : 1, sizeof(uint32_t));
                if (stsz_sizes) {
                    for (size_t i = 0; i < cnt; i++) {
                        stsz_sizes[i] = be_u32(box.body + 12 + i * 4);
                    }
                    stsz_sizes_n = cnt;
                }
            }
        } else if (memcmp(box.btype, "stco", 4) == 0 && box.body_len >= 8) {
            size_t cnt = be_u32(box.body + 4);
            size_t max_c = (box.body_len - 8) / 4;
            if (cnt > max_c) cnt = max_c;
            free(chunk_offs);
            chunk_offs = calloc(cnt > 0 ? cnt : 1, sizeof(uint64_t));
            if (chunk_offs) {
                for (size_t i = 0; i < cnt; i++) chunk_offs[i] = be_u32(box.body + 8 + i * 4);
                chunk_n = cnt;
            }
        } else if (memcmp(box.btype, "co64", 4) == 0 && box.body_len >= 8) {
            size_t cnt = be_u32(box.body + 4);
            size_t max_c = (box.body_len - 8) / 8;
            if (cnt > max_c) cnt = max_c;
            free(chunk_offs);
            chunk_offs = calloc(cnt > 0 ? cnt : 1, sizeof(uint64_t));
            if (chunk_offs) {
                for (size_t i = 0; i < cnt; i++) chunk_offs[i] = be_u64(box.body + 8 + i * 8);
                chunk_n = cnt;
            }
        }
    }

    if (stsz_count > 0 && chunk_n > 0 && stsc_n > 0) {
        size_t alloc_n = stsz_count < 262144 ? stsz_count : 262144;
        mp4_sample_t *samps = calloc(alloc_n, sizeof(*samps));
        if (samps) {
            size_t stts_idx = 0;
            uint32_t stts_rem = stts_n > 0 ? stts[0].count : 0;
            uint64_t cur_dts = 0;
            size_t sidx = 0;

            for (size_t ci = 0; ci < chunk_n && sidx < alloc_n; ci++) {
                uint32_t chunk_num = (uint32_t)(ci + 1);
                uint32_t spc = 1;
                for (size_t k = stsc_n; k > 0; k--) {
                    if (stsc[k - 1].first_chunk <= chunk_num) { spc = stsc[k - 1].spc; break; }
                }
                uint64_t off = chunk_offs[ci];
                for (uint32_t j = 0; j < spc && sidx < alloc_n; j++) {
                    uint32_t sz = stsz_default > 0 ? stsz_default
                                                   : (sidx < stsz_sizes_n ? stsz_sizes[sidx] : 0);
                    samps[sidx].offset = off;
                    samps[sidx].size = sz;
                    samps[sidx].dts = cur_dts;
                    off += sz;
                    if (stts_idx < stts_n) {
                        cur_dts += stts[stts_idx].delta;
                        if (stts_rem > 0) stts_rem--;
                        if (stts_rem == 0) {
                            stts_idx++;
                            stts_rem = (stts_idx < stts_n) ? stts[stts_idx].count : 0;
                        }
                    }
                    sidx++;
                }
            }
            *out_samples = samps;
            *out_count = sidx;
        }
    }

    free(stts); free(stsc); free(stsz_sizes); free(chunk_offs);
}

static bool parse_mp4_trak(const uint8_t *buf, size_t len, mp4_state_t *mp4, sb_stream_info_t *info) {
    uint32_t track_id = 1;
    uint32_t timescale = 44100;
    uint64_t dur_ticks = 0;
    bool has_codec = false;
    sb_stream_info_t tmp_info;
    memset(&tmp_info, 0, sizeof(tmp_info));
    tmp_info.sample_rate = 44100;
    mp4_sample_t *samps = NULL;
    size_t samp_cnt = 0;

    sb_slice_t s = sb_slice_from(buf, len);
    mp4_box_t box;
    while (next_mp4_box(&s, &box)) {
        if (memcmp(box.btype, "tkhd", 4) == 0 && box.body_len >= 24) {
            uint8_t ver = box.body[0];
            track_id = (ver == 1) ? be_u32(box.body + 20) : be_u32(box.body + 12);
        } else if (memcmp(box.btype, "mdia", 4) == 0) {
            sb_slice_t ms = sb_slice_from(box.body, box.body_len);
            mp4_box_t mb;
            while (next_mp4_box(&ms, &mb)) {
                if (memcmp(mb.btype, "mdhd", 4) == 0 && mb.body_len >= 20) {
                    uint8_t ver = mb.body[0];
                    if (ver == 1 && mb.body_len >= 32) {
                        timescale = be_u32(mb.body + 20);
                        dur_ticks = be_u64(mb.body + 24);
                    } else if (ver == 0) {
                        timescale = be_u32(mb.body + 12);
                        dur_ticks = be_u32(mb.body + 16);
                    }
                } else if (memcmp(mb.btype, "minf", 4) == 0) {
                    sb_slice_t is = sb_slice_from(mb.body, mb.body_len);
                    mp4_box_t ib;
                    while (next_mp4_box(&is, &ib)) {
                        if (memcmp(ib.btype, "stbl", 4) == 0) {
                            parse_mp4_stbl(ib.body, ib.body_len, &has_codec, &tmp_info,
                                           &samps, &samp_cnt);
                        }
                    }
                }
            }
        }
    }

    if (!has_codec) {
        free(samps);
        return false;
    }
    mp4->track_id = track_id;
    mp4->timescale = timescale > 0 ? timescale : 1;
    mp4->duration_ticks = dur_ticks;
    mp4->samples = samps;
    mp4->sample_count = samp_cnt;
    *info = tmp_info;
    return true;
}

typedef struct { uint32_t tid; uint32_t def_dur; uint32_t def_sz; } trex_t;

static bool parse_mp4_moov(const uint8_t *buf, size_t len, mp4_state_t *mp4,
                           sb_stream_info_t *info, double *mvhd_dur) {
    *mvhd_dur = 0.0;
    trex_t trexes[16];
    size_t trex_n = 0;
    bool chosen = false;

    sb_slice_t s = sb_slice_from(buf, len);
    mp4_box_t box;
    while (next_mp4_box(&s, &box)) {
        if (memcmp(box.btype, "mvhd", 4) == 0 && box.body_len >= 20) {
            uint8_t ver = box.body[0];
            if (ver == 1 && box.body_len >= 32) {
                uint32_t ts = be_u32(box.body + 20);
                uint64_t dur = be_u64(box.body + 24);
                if (ts > 0) *mvhd_dur = (double)dur / (double)ts;
            } else if (ver == 0) {
                uint32_t ts = be_u32(box.body + 12);
                uint32_t dur = be_u32(box.body + 16);
                if (ts > 0) *mvhd_dur = (double)dur / (double)ts;
            }
        } else if (memcmp(box.btype, "mvex", 4) == 0) {
            sb_slice_t vs = sb_slice_from(box.body, box.body_len);
            mp4_box_t vb;
            while (next_mp4_box(&vs, &vb)) {
                if (memcmp(vb.btype, "trex", 4) == 0 && vb.body_len >= 20 && trex_n < 16) {
                    trexes[trex_n].tid = be_u32(vb.body + 4);
                    trexes[trex_n].def_dur = be_u32(vb.body + 12);
                    trexes[trex_n].def_sz = be_u32(vb.body + 16);
                    trex_n++;
                }
            }
        } else if (memcmp(box.btype, "trak", 4) == 0 && !chosen) {
            if (parse_mp4_trak(box.body, box.body_len, mp4, info)) {
                chosen = true;
            }
        }
    }

    if (!chosen) return false;
    for (size_t i = 0; i < trex_n; i++) {
        if (trexes[i].tid == mp4->track_id) {
            mp4->default_sample_duration = trexes[i].def_dur;
            mp4->default_sample_size = trexes[i].def_sz;
            break;
        }
    }
    return true;
}

static void parse_mp4_sidx(const uint8_t *buf, size_t len, uint64_t sidx_end,
                           sidx_seg_t **arr, size_t *cnt) {
    if (len < 24) return;
    uint8_t ver = buf[0];
    uint32_t timescale = be_u32(buf + 8);
    if (timescale == 0) return;

    uint64_t ept = 0, first_off = 0;
    size_t pos = 0;
    if (ver == 0) {
        ept = be_u32(buf + 12);
        first_off = be_u32(buf + 16);
        pos = 20;
    } else {
        if (len < 32) return;
        ept = be_u64(buf + 12);
        first_off = be_u64(buf + 20);
        pos = 28;
    }
    if (pos + 4 > len) return;
    size_t ref_cnt = be_u16(buf + pos + 2);
    pos += 4;
    if (ref_cnt == 0) return;

    sidx_seg_t *p = realloc(*arr, (*cnt + ref_cnt) * sizeof(*p));
    if (!p) return;
    *arr = p;

    uint64_t cur_off = sidx_end + first_off;
    uint64_t cur_time = ept;
    for (size_t i = 0; i < ref_cnt && pos + 12 <= len; i++) {
        uint32_t w0 = be_u32(buf + pos);
        uint32_t dur = be_u32(buf + pos + 4);
        uint32_t ref_type = w0 >> 31;
        uint64_t ref_sz = w0 & 0x7FFFFFFFU;
        if (ref_type == 0) {
            (*arr)[*cnt].offset = cur_off;
            (*arr)[*cnt].start_secs = (double)cur_time / (double)timescale;
            (*arr)[*cnt].duration_secs = (double)dur / (double)timescale;
            (*cnt)++;
        }
        cur_off += ref_sz;
        cur_time += dur;
        pos += 12;
    }
}

static void parse_mp4_moof(const uint8_t *buf, size_t len, uint64_t moof_start,
                           const mp4_state_t *mp4, mp4_sample_t **out_samps, size_t *out_cnt) {
    mp4_sample_t *arr = NULL;
    size_t cnt = 0, cap = 0;

    sb_slice_t s = sb_slice_from(buf, len);
    mp4_box_t box;
    while (next_mp4_box(&s, &box)) {
        if (memcmp(box.btype, "traf", 4) != 0) continue;
        uint32_t tid = 0;
        uint64_t base_off = moof_start;
        uint32_t def_dur = mp4->default_sample_duration;
        uint32_t def_sz = mp4->default_sample_size;
        uint64_t base_dts = 0;
        const uint8_t *truns[32];
        size_t trun_lens[32];
        size_t trun_n = 0;

        sb_slice_t ts = sb_slice_from(box.body, box.body_len);
        mp4_box_t tb;
        while (next_mp4_box(&ts, &tb)) {
            if (memcmp(tb.btype, "tfhd", 4) == 0 && tb.body_len >= 8) {
                uint32_t flags = ((uint32_t)tb.body[1] << 16) | ((uint32_t)tb.body[2] << 8) | tb.body[3];
                tid = be_u32(tb.body + 4);
                size_t p = 8;
                if ((flags & 0x01U) && p + 8 <= tb.body_len) { base_off = be_u64(tb.body + p); p += 8; }
                if (flags & 0x02U) p += 4;
                if ((flags & 0x08U) && p + 4 <= tb.body_len) { def_dur = be_u32(tb.body + p); p += 4; }
                if ((flags & 0x10U) && p + 4 <= tb.body_len) { def_sz = be_u32(tb.body + p); }
            } else if (memcmp(tb.btype, "tfdt", 4) == 0 && tb.body_len >= 8) {
                uint8_t ver = tb.body[0];
                if (ver == 1 && tb.body_len >= 12) base_dts = be_u64(tb.body + 4);
                else if (ver == 0) base_dts = be_u32(tb.body + 4);
            } else if (memcmp(tb.btype, "trun", 4) == 0 && trun_n < 32) {
                truns[trun_n] = tb.body;
                trun_lens[trun_n] = tb.body_len;
                trun_n++;
            }
        }

        if (tid != 0 && tid != mp4->track_id) continue;

        uint64_t cur_dts = base_dts;
        uint64_t cur_off = base_off;
        for (size_t ti = 0; ti < trun_n; ti++) {
            const uint8_t *tr = truns[ti];
            size_t tlen = trun_lens[ti];
            if (tlen < 8) continue;
            uint32_t flags = ((uint32_t)tr[1] << 16) | ((uint32_t)tr[2] << 8) | tr[3];
            size_t scnt = be_u32(tr + 4);
            if (scnt > 65536) scnt = 65536;
            size_t p = 8;
            if ((flags & 0x01U) && p + 4 <= tlen) {
                int32_t doff = (int32_t)be_u32(tr + p);
                int64_t sum = (int64_t)base_off + (int64_t)doff;
                cur_off = sum > 0 ? (uint64_t)sum : 0;
                p += 4;
            }
            if (flags & 0x04U) p += 4;
            bool has_dur = (flags & 0x100U) != 0;
            bool has_sz  = (flags & 0x200U) != 0;
            bool has_flg = (flags & 0x400U) != 0;
            bool has_cto = (flags & 0x800U) != 0;

            if (cnt + scnt > cap) {
                size_t nc = cnt + scnt;
                mp4_sample_t *np = realloc(arr, nc * sizeof(*np));
                if (!np) break;
                arr = np;
                cap = nc;
            }
            for (size_t i = 0; i < scnt; i++) {
                uint32_t dur = def_dur;
                uint32_t sz = def_sz;
                if (has_dur && p + 4 <= tlen) { dur = be_u32(tr + p); p += 4; }
                if (has_sz && p + 4 <= tlen) { sz = be_u32(tr + p); p += 4; }
                if (has_flg) p += 4;
                if (has_cto) p += 4;
                arr[cnt].offset = cur_off;
                arr[cnt].size = sz;
                arr[cnt].dts = cur_dts;
                cnt++;
                cur_off += sz;
                cur_dts += dur;
            }
        }
    }

    *out_samps = arr;
    *out_cnt = cnt;
}

/* =========================================================================
 * Unified Demuxer
 * ========================================================================= */

struct sb_demux {
    bool is_mp4;
    sb_source_t *src;
    sb_stream_info_t info;
    union {
        webm_state_t webm;
        mp4_state_t mp4;
    } u;
};

static bool webm_open(sb_demux_t *d, sb_track_err_t *err) {
    webm_state_t *w = &d->u.webm;
    w->timecode_scale_ns = 1000000ULL;

    uint32_t id = 0; bool has_sz = false; uint64_t sz = 0;
    if (read_ebml_header(d->src, &id, &has_sz, &sz, err) <= 0 || id != ID_EBML) {
        sb_track_err_set(err, SB_TRACK_FAILED, "missing EBML header");
        return false;
    }
    if (has_sz && !sb_source_seek(d->src, sb_source_pos(d->src) + sz, err)) return false;

    if (read_ebml_header(d->src, &id, &has_sz, &sz, err) <= 0 || id != ID_SEGMENT) {
        sb_track_err_set(err, SB_TRACK_FAILED, "missing Matroska Segment");
        return false;
    }
    w->segment_data_start = sb_source_pos(d->src);
    w->has_segment_end = has_sz;
    w->segment_end = has_sz ? (w->segment_data_start + sz) : 0;

    bool has_dur = false, found_track = false, found_cluster = false;
    double dur_ticks = 0.0;

    while (!w->has_segment_end || sb_source_pos(d->src) < w->segment_end) {
        uint64_t elem_start = sb_source_pos(d->src);
        int r = read_ebml_header(d->src, &id, &has_sz, &sz, err);
        if (r < 0) return false;
        if (r == 0) break;

        if (id == ID_SEEK_HEAD && has_sz) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, sz, 256 * 1024, &buf, &len, err)) return false;
            uint64_t cpos = 0;
            if (parse_seek_head_for_cues(buf, len, &cpos)) {
                w->has_cues_offset = true;
                w->cues_offset = w->segment_data_start + cpos;
            }
            free(buf);
        } else if (id == ID_INFO && has_sz) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, sz, 256 * 1024, &buf, &len, err)) return false;
            parse_webm_info(buf, len, &w->timecode_scale_ns, &has_dur, &dur_ticks);
            free(buf);
        } else if (id == ID_TRACKS && has_sz) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, sz, 512 * 1024, &buf, &len, err)) return false;
            parse_webm_tracks(buf, len, &found_track, &w->track_number, &d->info);
            free(buf);
        } else if (id == ID_CUES && has_sz) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, sz, 4 * 1024 * 1024, &buf, &len, err)) return false;
            free(w->cues);
            parse_webm_cues(buf, len, &w->cues, &w->cue_count);
            w->cues_loaded = true;
            free(buf);
        } else if (id == ID_CLUSTER) {
            w->first_cluster_pos = elem_start;
            found_cluster = true;
            if (!sb_source_seek(d->src, elem_start, err)) return false;
            break;
        } else if (has_sz) {
            if (!sb_source_seek(d->src, sb_source_pos(d->src) + sz, err)) return false;
        } else {
            break;
        }
    }

    if (!found_track || !found_cluster) {
        sb_track_err_set(err, SB_TRACK_FAILED, !found_track ? "no audio track in WebM" : "no WebM clusters");
        return false;
    }
    if (has_dur) {
        d->info.duration_secs = dur_ticks * (double)w->timecode_scale_ns / 1e9;
    }
    return true;
}

static bool mp4_open(sb_demux_t *d, sb_track_err_t *err) {
    mp4_state_t *m = &d->u.mp4;
    uint64_t pos = 0;
    bool has_track = false;
    double mvhd_dur = 0.0;

    for (;;) {
        if (!sb_source_seek(d->src, pos, err)) return false;
        uint8_t btype[4]; uint64_t data_start = 0, box_end = 0;
        int r = read_mp4_box_header(d->src, pos, btype, &data_start, &box_end, err);
        if (r < 0) return false;
        if (r == 0) break;
        uint64_t data_len = box_end - data_start;

        if (memcmp(btype, "moov", 4) == 0) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, data_len, 8 * 1024 * 1024, &buf, &len, err)) return false;
            has_track = parse_mp4_moov(buf, len, m, &d->info, &mvhd_dur);
            free(buf);
            if (!has_track) {
                sb_track_err_set(err, SB_TRACK_FAILED, "no supported audio track in moov");
                return false;
            }
        } else if (memcmp(btype, "sidx", 4) == 0) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, data_len, 2 * 1024 * 1024, &buf, &len, err)) return false;
            parse_mp4_sidx(buf, len, box_end, &m->sidx, &m->sidx_count);
            free(buf);
        } else if (memcmp(btype, "moof", 4) == 0) {
            m->has_first_moof = true;
            m->first_moof_offset = pos;
            break;
        } else if (memcmp(btype, "mdat", 4) == 0 && has_track && m->sample_count > 0) {
            break;
        }

        if (box_end <= pos) break;
        pos = box_end;
    }

    if (!has_track) {
        sb_track_err_set(err, SB_TRACK_FAILED, "no supported audio track in MP4");
        return false;
    }
    m->fragmented = (m->has_first_moof || m->sample_count == 0);
    if (m->fragmented) {
        free(m->samples);
        m->samples = NULL;
        m->sample_count = 0;
    }
    m->next_box_offset = m->has_first_moof ? m->first_moof_offset : pos;

    double sidx_dur = 0.0;
    for (size_t i = 0; i < m->sidx_count; i++) sidx_dur += m->sidx[i].duration_secs;
    if (m->duration_ticks > 0 && m->timescale > 0) {
        d->info.duration_secs = (double)m->duration_ticks / (double)m->timescale;
    } else if (sidx_dur > 0.0) {
        d->info.duration_secs = sidx_dur;
    } else {
        d->info.duration_secs = mvhd_dur;
    }
    if (d->info.codec == SB_CODEC_OPUS) d->info.sample_rate = 48000;
    else if (d->info.sample_rate == 0) d->info.sample_rate = 44100;
    return true;
}

sb_demux_t *sb_demux_open(sb_source_t *src, sb_track_err_t *err) {
    if (!src) return NULL;
    uint8_t magic[12];
    if (!sb_source_read_exact(src, magic, sizeof(magic), err) ||
        !sb_source_seek(src, 0, err)) {
        sb_source_close(src);
        return NULL;
    }

    sb_demux_t *d = calloc(1, sizeof(*d));
    if (!d) {
        sb_source_close(src);
        return NULL;
    }
    d->src = src;

    if (magic[0] == 0x1A && magic[1] == 0x45 && magic[2] == 0xDF && magic[3] == 0xA3) {
        d->is_mp4 = false;
        if (!webm_open(d, err)) { sb_demux_free(d); return NULL; }
    } else if (memcmp(magic + 4, "ftyp", 4) == 0 || memcmp(magic + 4, "moov", 4) == 0 ||
               memcmp(magic + 4, "free", 4) == 0 || memcmp(magic + 4, "wide", 4) == 0) {
        d->is_mp4 = true;
        if (!mp4_open(d, err)) { sb_demux_free(d); return NULL; }
    } else {
        sb_track_err_set(err, SB_TRACK_FAILED, "unsupported container magic");
        sb_demux_free(d);
        return NULL;
    }
    return d;
}

void sb_demux_free(sb_demux_t *d) {
    if (!d) return;
    if (d->is_mp4) {
        free(d->u.mp4.sidx);
        free(d->u.mp4.samples);
    } else {
        webm_clear_frames(&d->u.webm);
        free(d->u.webm.cues);
    }
    sb_source_close(d->src);
    free(d);
}

const sb_stream_info_t *sb_demux_info(const sb_demux_t *d) {
    return d ? &d->info : NULL;
}

static int webm_next_packet(sb_demux_t *d, sb_buf_t *out, sb_track_err_t *err) {
    webm_state_t *w = &d->u.webm;
    for (;;) {
        if (w->pf_head) {
            pending_frame_t *f = w->pf_head;
            w->pf_head = f->next;
            if (!w->pf_head) w->pf_tail = NULL;
            w->last_block_ticks = f->ts_ticks;
            sb_buf_clear(out);
            bool ok = sb_buf_append(out, f->data, f->len);
            free(f->data);
            free(f);
            return ok ? 1 : -1;
        }

        uint64_t pos = sb_source_pos(d->src);
        if (w->has_segment_end && pos >= w->segment_end) return 0;
        if (w->has_cluster_end && pos >= w->cluster_end) w->has_cluster_end = false;

        uint32_t eid = 0; bool has_sz = false; uint64_t sz = 0;
        int r = read_ebml_header(d->src, &eid, &has_sz, &sz, err);
        if (r <= 0) return r;

        if (eid == ID_CLUSTER) {
            uint64_t ds = sb_source_pos(d->src);
            w->has_cluster_end = has_sz;
            w->cluster_end = has_sz ? (ds + sz) : 0;
            w->cluster_timecode = 0;
        } else if (eid == ID_CLUSTER_TIMECODE && has_sz) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, sz, 16, &buf, &len, err)) return -1;
            w->cluster_timecode = read_be_uint(buf, len);
            free(buf);
        } else if (eid == ID_SIMPLE_BLOCK) {
            if (!has_sz) { sb_track_err_set(err, SB_TRACK_FAILED, "unknown-size SimpleBlock"); return -1; }
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, sz, 4 * 1024 * 1024, &buf, &len, err)) return -1;
            bool ok = webm_push_block_frames(w, buf, len, err);
            free(buf);
            if (!ok) return -1;
        } else if (eid == ID_BLOCK_GROUP) {
            if (!has_sz) { sb_track_err_set(err, SB_TRACK_FAILED, "unknown-size BlockGroup"); return -1; }
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, sz, 4 * 1024 * 1024, &buf, &len, err)) return -1;
            sb_slice_t bs = sb_slice_from(buf, len);
            uint32_t cid = 0; const uint8_t *cdata = NULL; size_t clen = 0;
            bool ok = true;
            while (ok && parse_ebml_slice(&bs, &cid, &cdata, &clen)) {
                if (cid == ID_BLOCK) ok = webm_push_block_frames(w, cdata, clen, err);
            }
            free(buf);
            if (!ok) return -1;
        } else if (has_sz) {
            if (!sb_source_seek(d->src, sb_source_pos(d->src) + sz, err)) return -1;
        } else {
            return 0;
        }
    }
}

static int mp4_load_next_fragment(sb_demux_t *d, sb_track_err_t *err) {
    mp4_state_t *m = &d->u.mp4;
    for (;;) {
        if (!sb_source_seek(d->src, m->next_box_offset, err)) return -1;
        uint8_t btype[4]; uint64_t data_start = 0, box_end = 0;
        int r = read_mp4_box_header(d->src, m->next_box_offset, btype, &data_start, &box_end, err);
        if (r <= 0) return r;
        uint64_t box_start = m->next_box_offset;
        m->next_box_offset = box_end;

        if (memcmp(btype, "moof", 4) == 0) {
            uint8_t *buf = NULL; size_t len = 0;
            if (!read_alloc_exact(d->src, box_end - data_start, 2 * 1024 * 1024, &buf, &len, err)) return -1;
            mp4_sample_t *samps = NULL; size_t cnt = 0;
            parse_mp4_moof(buf, len, box_start, m, &samps, &cnt);
            free(buf);
            if (cnt > 0) {
                free(m->samples);
                m->samples = samps;
                m->sample_count = cnt;
                m->sample_idx = 0;
                return 1;
            }
            free(samps);
        }
        if (box_end <= box_start) return 0;
    }
}

static int mp4_next_packet(sb_demux_t *d, sb_buf_t *out, sb_track_err_t *err) {
    mp4_state_t *m = &d->u.mp4;
    for (;;) {
        if (m->sample_idx < m->sample_count) {
            mp4_sample_t s = m->samples[m->sample_idx++];
            if (s.size == 0) continue;
            if (sb_source_pos(d->src) != s.offset) {
                if (!sb_source_seek(d->src, s.offset, err)) return -1;
            }
            sb_buf_clear(out);
            if (!sb_buf_reserve(out, s.size)) return -1;
            if (!sb_source_read_exact(d->src, (uint8_t *)out->data, s.size, err)) return -1;
            out->len = s.size;
            out->data[out->len] = '\0';
            return 1;
        }
        if (!m->fragmented) return 0;
        int r = mp4_load_next_fragment(d, err);
        if (r <= 0) return r;
    }
}

int sb_demux_next_packet(sb_demux_t *d, sb_buf_t *out_pkt, sb_track_err_t *err) {
    if (!d || !out_pkt) return -1;
    return d->is_mp4 ? mp4_next_packet(d, out_pkt, err) : webm_next_packet(d, out_pkt, err);
}

static bool webm_seek(sb_demux_t *d, double secs, double *out_actual, sb_track_err_t *err) {
    webm_state_t *w = &d->u.webm;
    webm_clear_frames(w);
    w->has_cluster_end = false;

    if (secs <= 0.0) {
        if (!sb_source_seek(d->src, w->first_cluster_pos, err)) return false;
        w->cluster_timecode = 0;
        if (out_actual) *out_actual = 0.0;
        return true;
    }

    if (!w->cues_loaded) {
        w->cues_loaded = true;
        if (w->has_cues_offset && sb_source_seek(d->src, w->cues_offset, NULL)) {
            uint32_t cid = 0; bool hsz = false; uint64_t csz = 0;
            sb_track_err_t tmp_err;
            sb_track_err_clear(&tmp_err);
            if (read_ebml_header(d->src, &cid, &hsz, &csz, &tmp_err) == 1 && cid == ID_CUES && hsz) {
                uint8_t *buf = NULL; size_t len = 0;
                if (read_alloc_exact(d->src, csz, 4 * 1024 * 1024, &buf, &len, &tmp_err)) {
                    parse_webm_cues(buf, len, &w->cues, &w->cue_count);
                    free(buf);
                }
            }
        }
    }

    uint64_t target_ticks = (uint64_t)((secs * 1e9) / (double)w->timecode_scale_ns);
    uint64_t landed_ticks = 0;

    if (w->cue_count > 0) {
        size_t idx = 0;
        while (idx < w->cue_count && w->cues[idx].time_ticks <= target_ticks) idx++;
        if (idx > 0) idx--;
        uint64_t abs_pos = w->segment_data_start + w->cues[idx].cluster_pos;
        if (!sb_source_seek(d->src, abs_pos, err)) return false;
        w->cluster_timecode = w->cues[idx].time_ticks;
        landed_ticks = w->cues[idx].time_ticks;
    } else {
        if (!sb_source_seek(d->src, w->first_cluster_pos, err)) return false;
        uint64_t best_pos = w->first_cluster_pos;
        uint64_t best_ticks = 0;
        while (!w->has_segment_end || sb_source_pos(d->src) < w->segment_end) {
            uint64_t elem_start = sb_source_pos(d->src);
            uint32_t eid = 0; bool hsz = false; uint64_t esz = 0;
            int r = read_ebml_header(d->src, &eid, &hsz, &esz, err);
            if (r < 0) return false;
            if (r == 0) break;
            if (eid == ID_CLUSTER) {
                uint64_t cstart = sb_source_pos(d->src);
                uint64_t tc = 0;
                uint32_t tid = 0; bool thsz = false; uint64_t tsz = 0;
                if (read_ebml_header(d->src, &tid, &thsz, &tsz, err) == 1 &&
                    tid == ID_CLUSTER_TIMECODE && thsz) {
                    uint8_t *tb = NULL; size_t tl = 0;
                    if (!read_alloc_exact(d->src, tsz, 16, &tb, &tl, err)) return false;
                    tc = read_be_uint(tb, tl);
                    free(tb);
                }
                if (tc > target_ticks) break;
                best_pos = elem_start;
                best_ticks = tc;
                if (hsz) {
                    if (!sb_source_seek(d->src, cstart + esz, err)) return false;
                } else break;
            } else if (hsz) {
                if (!sb_source_seek(d->src, sb_source_pos(d->src) + esz, err)) return false;
            } else break;
        }
        if (!sb_source_seek(d->src, best_pos, err)) return false;
        w->cluster_timecode = best_ticks;
        landed_ticks = best_ticks;
    }

    sb_buf_t pkt;
    sb_buf_init(&pkt);
    for (;;) {
        int r = webm_next_packet(d, &pkt, err);
        if (r < 0) { sb_buf_free(&pkt); return false; }
        if (r == 0) break;
        if (w->last_block_ticks >= target_ticks) {
            landed_ticks = w->last_block_ticks;
            webm_push_front_frame(w, (const uint8_t *)pkt.data, pkt.len, w->last_block_ticks);
            break;
        }
        landed_ticks = w->last_block_ticks;
    }
    sb_buf_free(&pkt);

    if (out_actual) {
        *out_actual = (double)landed_ticks * (double)w->timecode_scale_ns / 1e9;
    }
    return true;
}

static size_t mp4_find_sample_idx(const mp4_sample_t *samps, size_t cnt, uint64_t target_dts) {
    size_t lo = 0, hi = cnt;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (samps[mid].dts <= target_dts) lo = mid + 1;
        else hi = mid;
    }
    return lo > 0 ? lo - 1 : 0;
}

static bool mp4_seek(sb_demux_t *d, double secs, double *out_actual, sb_track_err_t *err) {
    mp4_state_t *m = &d->u.mp4;
    double clamped = secs > 0.0 ? secs : 0.0;
    uint64_t target_dts = (uint64_t)(clamped * (double)m->timescale);

    if (!m->fragmented) {
        size_t idx = mp4_find_sample_idx(m->samples, m->sample_count, target_dts);
        m->sample_idx = idx;
        if (out_actual) {
            *out_actual = (idx < m->sample_count)
                              ? ((double)m->samples[idx].dts / (double)m->timescale)
                              : 0.0;
        }
        return true;
    }

    free(m->samples);
    m->samples = NULL;
    m->sample_count = 0;
    m->sample_idx = 0;

    if (m->sidx_count > 0) {
        size_t idx = 0;
        while (idx < m->sidx_count && m->sidx[idx].start_secs <= clamped) idx++;
        if (idx > 0) idx--;
        m->next_box_offset = m->sidx[idx].offset;
        int r = mp4_load_next_fragment(d, err);
        if (r < 0) return false;
        if (r == 1) {
            size_t si = mp4_find_sample_idx(m->samples, m->sample_count, target_dts);
            m->sample_idx = si;
            if (out_actual) {
                *out_actual = (si < m->sample_count)
                                  ? ((double)m->samples[si].dts / (double)m->timescale)
                                  : m->sidx[idx].start_secs;
            }
            return true;
        }
        if (out_actual) *out_actual = m->sidx[idx].start_secs;
        return true;
    }

    if (!m->has_first_moof) {
        if (out_actual) *out_actual = 0.0;
        return true;
    }
    m->next_box_offset = m->first_moof_offset;
    for (;;) {
        int r = mp4_load_next_fragment(d, err);
        if (r < 0) return false;
        if (r == 0) break;
        if (m->sample_count > 0 && m->samples[m->sample_count - 1].dts >= target_dts) {
            size_t si = mp4_find_sample_idx(m->samples, m->sample_count, target_dts);
            m->sample_idx = si;
            if (out_actual) {
                *out_actual = (double)m->samples[si].dts / (double)m->timescale;
            }
            return true;
        }
    }
    if (out_actual) *out_actual = 0.0;
    return true;
}

bool sb_demux_seek(sb_demux_t *d, double secs, double *out_actual, sb_track_err_t *err) {
    if (!d) return false;
    return d->is_mp4 ? mp4_seek(d, secs, out_actual, err) : webm_seek(d, secs, out_actual, err);
}
