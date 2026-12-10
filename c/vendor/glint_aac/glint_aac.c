/* Pure-C11 port of glint AAC-LC decoder (MIT License, clean-room ISO/IEC 14496-3).
 * Original C++ implementation Copyright (c) 2026 glint contributors (CrispStrobe/glint). */

#include "glint_aac.h"
#include "glint_aac_tables.h"

#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
    bool overrun;
} bit_reader_t;

static inline size_t br_left(const bit_reader_t *br) {
    return (br->len * 8 > br->pos) ? (br->len * 8 - br->pos) : 0;
}

static inline int br_get1(bit_reader_t *br) {
    size_t byte = br->pos >> 3;
    int bit = 7 - (int)(br->pos & 7);
    if (byte >= br->len) {
        br->overrun = true;
        br->pos++;
        return 0;
    }
    int v = (br->data[byte] >> bit) & 1;
    br->pos++;
    return v;
}

static inline uint32_t br_get(bit_reader_t *br, int n) {
    uint32_t v = 0;
    while (n-- > 0) {
        v = (v << 1) | (uint32_t)br_get1(br);
    }
    return v;
}

static inline void br_byte_align(bit_reader_t *br) {
    size_t rem = br->pos & 7;
    if (rem != 0) br->pos += (8 - rem);
}

/* ---------- Huffman trees ---------- */

typedef struct {
    int32_t child[600][2];
    int nodes;
} huff_tree_t;

static void huff_reset(huff_tree_t *h) {
    h->nodes = 1;
    h->child[0][0] = 0;
    h->child[0][1] = 0;
}

static void huff_insert(huff_tree_t *h, uint32_t code, int nbits, int leaf) {
    int at = 0;
    for (int i = nbits - 1; i >= 0; i--) {
        int b = (int)((code >> i) & 1U);
        if (i == 0) {
            h->child[at][b] = ~leaf;
            return;
        }
        if (h->child[at][b] <= 0) {
            if (h->nodes >= 600) return;
            h->child[at][b] = h->nodes;
            h->child[h->nodes][0] = 0;
            h->child[h->nodes][1] = 0;
            h->nodes++;
        }
        at = h->child[at][b];
    }
}

static int huff_decode(const huff_tree_t *h, bit_reader_t *br) {
    int at = 0;
    for (int g = 0; g < 24; g++) {
        int32_t nx = h->child[at][br_get1(br)];
        if (nx <= 0) return ~nx;
        at = nx;
    }
    return -1;
}

/* ---------- Fast IMDCT plans (N = 2048 long, N = 256 short) ---------- */

typedef struct {
    int N;
    int H;
    int log2H;
    int brev[512];
    double fw_re[512];
    double fw_im[512];
    double tw_re[512];
    double tw_im[512];
} imdct_plan_t;

static void imdct_plan_init(imdct_plan_t *p, int n) {
    p->N = n;
    p->H = n / 4;
    p->log2H = 0;
    while ((1 << p->log2H) < p->H) p->log2H++;
    for (int i = 0; i < p->H; i++) {
        unsigned r = 0;
        for (int b = 0; b < p->log2H; b++) r = (r << 1) | (((unsigned)i >> b) & 1U);
        p->brev[i] = (int)r;
    }
    for (int j = 0; j < p->H; j++) {
        p->fw_re[j] = cos(2.0 * M_PI * (double)j / (double)p->H);
        p->fw_im[j] = sin(2.0 * M_PI * (double)j / (double)p->H);
    }
    int M = n / 2;
    for (int k = 0; k < p->H; k++) {
        p->tw_re[k] = cos(M_PI * ((double)k + 0.125) / (double)M);
        p->tw_im[k] = -sin(M_PI * ((double)k + 0.125) / (double)M);
    }
}

static void imdct_plan_run(const imdct_plan_t *p, const double *spec, double *x,
                           double *re, double *im, double *u) {
    const int M = p->N / 2;
    const int Q = p->H;
    for (int k = 0; k < p->H; k++) {
        double A = spec[2 * k] * 0.5;
        double B = -spec[M - 1 - 2 * k] * 0.5;
        double twr = p->tw_re[k], twi = p->tw_im[k];
        re[k] = A * twr + B * twi;
        im[k] = -A * twi + B * twr;
    }
    for (int i = 0; i < p->H; i++) {
        int r = p->brev[i];
        if (r > i) {
            double tr = re[i]; re[i] = re[r]; re[r] = tr;
            double ti = im[i]; im[i] = im[r]; im[r] = ti;
        }
    }
    for (int len = 2; len <= p->H; len <<= 1) {
        int half = len >> 1;
        int stride = p->H / len;
        for (int base = 0; base < p->H; base += len) {
            for (int j = 0; j < half; j++) {
                double wr = p->fw_re[j * stride];
                double wi = p->fw_im[j * stride];
                int a = base + j, b = a + half;
                double xr = re[b] * wr - im[b] * wi;
                double xi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - xr;
                im[b] = im[a] - xi;
                re[a] += xr;
                im[a] += xi;
            }
        }
    }
    const double inv = 2.0 / (double)p->H;
    for (int nn = 0; nn < p->H; nn++) {
        double R = re[nn] * inv;
        double I = im[nn] * inv;
        double twr = p->tw_re[nn], twi = p->tw_im[nn];
        u[2 * nn] = R * twr + I * twi;
        u[M - 1 - 2 * nn] = -R * twi + I * twr;
    }
    for (int nn = 0; nn < Q; nn++) {
        double b = u[Q + nn] * 0.5;
        double a = -u[nn] * 0.5;
        x[nn] = b;
        x[2 * Q - 1 - nn] = -b;
        x[3 * Q + nn] = a;
        x[3 * Q - 1 - nn] = a;
    }
}

/* ---------- Shared immutable tables (initialized once via pthread_once) ---------- */

static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static huff_tree_t g_spec[11];
static huff_tree_t g_scf;
static imdct_plan_t g_imdct_long;
static imdct_plan_t g_imdct_short;
static double g_win_long[2][1024];
static double g_win_short[2][128];

static void kbd_init(double *w, double alpha, int half) {
    double cum[1024];
    const double a2 = (alpha * M_PI / (double)half) * (alpha * M_PI / (double)half);
    double sum = 0.0;
    for (int i = 0; i < half; i++) {
        const double t = (double)i * (double)(half - i) * a2;
        double b = 1.0;
        for (int j = 50; j > 0; j--) b = b * t / ((double)j * (double)j) + 1.0;
        sum += b;
        cum[i] = sum;
    }
    sum += 1.0;
    for (int i = 0; i < half; i++) w[i] = sqrt(cum[i] / sum);
}

static void init_global_tables(void) {
    for (int bk = 0; bk < 11; bk++) {
        huff_reset(&g_spec[bk]);
        int sz = kBookSize[bk];
        for (int idx = 0; idx < sz; idx++) {
            int nb = kSpecBits[bk][idx];
            if (nb == 0) continue;
            huff_insert(&g_spec[bk], kSpecCodes[bk][idx], nb, idx);
        }
    }
    huff_reset(&g_scf);
    for (int i = 0; i < 121; i++) {
        if (kScfBits[i] == 0) continue;
        huff_insert(&g_scf, kScfCodes[i], kScfBits[i], i);
    }
    imdct_plan_init(&g_imdct_long, 2048);
    imdct_plan_init(&g_imdct_short, 256);

    for (int n = 0; n < 1024; n++) {
        g_win_long[0][n] = sin(M_PI / 2048.0 * ((double)n + 0.5));
    }
    for (int n = 0; n < 128; n++) {
        g_win_short[0][n] = sin(M_PI / 256.0 * ((double)n + 0.5));
    }
    kbd_init(g_win_long[1], 4.0, 1024);
    kbd_init(g_win_short[1], 6.0, 128);
}

/* ---------- Per-instance decoder state ---------- */

typedef struct {
    int window_sequence;
    int window_shape;
    int max_sfb;
    int num_windows;
    int num_window_groups;
    int group_len[8];
    int window_group_of[8];
} aac_ics_t;

typedef struct {
    int order;
    int length;
    int direction;
    double lpc[13];
} aac_tns_filter_t;

struct glint_aac_dec {
    int sr_index;
    int channels;
    uint32_t pns_state;
    aac_ics_t ics[2];
    int book[2][8 * 52];
    int sf[2][8 * 52];
    double coef[2][1024];
    aac_tns_filter_t tns[2][8][3];
    int tns_nf[2][8];
    int ms_mask_present;
    int is_cpe_common;
    int is_cpe_ms;
    uint8_t ms_used[8 * 52];
    double overlap[2][1024];
    int prev_window_shape[2];
    /* Heap-backed scratch buffers (keeps thread stack usage < 2 KB under musl) */
    double tmp_re[512];
    double tmp_im[512];
    double tmp_u[1024];
    double tmp_time[2048];
    double tmp_x[2048];
    double tmp_nat[1024];
    float tmp_ch_pcm[2][1024];
};

glint_aac_dec_t *glint_aac_new(void) {
    pthread_once(&g_init_once, init_global_tables);
    glint_aac_dec_t *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->pns_state = 0x1234567U;
    return d;
}

void glint_aac_free(glint_aac_dec_t *d) {
    free(d);
}

void glint_aac_reset(glint_aac_dec_t *d) {
    if (!d) return;
    memset(d->overlap, 0, sizeof(d->overlap));
    d->prev_window_shape[0] = 0;
    d->prev_window_shape[1] = 0;
    d->pns_state = 0x1234567U;
}

int glint_aac_sr_index(uint32_t sample_rate) {
    for (int i = 0; i < kNumSampleRates; i++) {
        if ((uint32_t)kSampleRates[i] == sample_rate) return i;
    }
    return -1;
}

static double pns_rand(glint_aac_dec_t *d) {
    uint32_t x = d->pns_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    d->pns_state = x;
    return (double)(x >> 8) * (2.0 / 16777216.0) - 1.0;
}

static int parse_ics_info(bit_reader_t *br, aac_ics_t *ics, int sr_index) {
    (void)br_get1(br); /* ics_reserved_bit */
    ics->window_sequence = (int)br_get(br, 2);
    ics->window_shape = br_get1(br);
    if (ics->window_sequence == 2) {
        ics->max_sfb = (int)br_get(br, 4);
        if (ics->max_sfb > kNumSwbShort[sr_index]) return -1;
        int grouping = (int)br_get(br, 7);
        ics->num_windows = 8;
        ics->num_window_groups = 1;
        ics->group_len[0] = 1;
        ics->window_group_of[0] = 0;
        for (int w = 1; w < 8; w++) {
            int shares = (grouping >> (6 - (w - 1))) & 1;
            if (shares) {
                ics->group_len[ics->num_window_groups - 1]++;
            } else {
                ics->group_len[ics->num_window_groups] = 1;
                ics->num_window_groups++;
            }
            ics->window_group_of[w] = ics->num_window_groups - 1;
        }
    } else {
        ics->max_sfb = (int)br_get(br, 6);
        if (ics->max_sfb > kNumSwbLong[sr_index]) return -1;
        if (br_get1(br)) return -1; /* predictor_data_present unsupported */
        ics->num_windows = 1;
        ics->num_window_groups = 1;
        ics->group_len[0] = 1;
        ics->window_group_of[0] = 0;
    }
    return 0;
}

static void dequant_band(glint_aac_dec_t *d, int ch, int bk, int sf, int i0, int i1) {
    if (i0 < 0) i0 = 0;
    if (i1 > 1024) i1 = 1024;
    if (i0 >= i1) return;
    if (sf < -200) sf = -200;
    if (sf > 400) sf = 400;
    if (bk == 0) {
        for (int i = i0; i < i1; i++) d->coef[ch][i] = 0.0;
    } else if (bk == 13) {
        double e = 0.0;
        for (int i = i0; i < i1; i++) {
            double r = pns_rand(d);
            d->coef[ch][i] = r;
            e += r * r;
        }
        int w = i1 - i0;
        double target = pow(2.0, 0.25 * (double)(sf - 100));
        double norm = (e > 0.0) ? target * sqrt((double)w / e) : 0.0;
        for (int i = i0; i < i1; i++) d->coef[ch][i] *= norm;
    } else if (bk == 14 || bk == 15) {
        for (int i = i0; i < i1; i++) d->coef[ch][i] = 0.0;
    } else {
        double gain = pow(2.0, 0.25 * (double)(sf - 100));
        for (int i = i0; i < i1; i++) {
            double v = d->coef[ch][i];
            double a = fabs(v);
            d->coef[ch][i] = (v < 0.0 ? -1.0 : 1.0) * a * cbrt(a) * gain;
        }
    }
}

static void inverse_quant(glint_aac_dec_t *d, int ch) {
    const aac_ics_t *ics = &d->ics[ch];
    const int sr = d->sr_index;
    if (ics->window_sequence == 2) {
        const uint16_t *swb = kSwbOffsetShort[sr];
        int nb = 0, k = 0;
        for (int g = 0; g < ics->num_window_groups; g++) {
            for (int b = 0; b < ics->max_sfb; b++) {
                int width = (int)(swb[b + 1] - swb[b]) * ics->group_len[g];
                dequant_band(d, ch, d->book[ch][nb], d->sf[ch][nb], k, k + width);
                k += width;
                nb++;
            }
        }
    } else {
        const uint16_t *swb = kSwbOffsetLong[sr];
        for (int b = 0; b < ics->max_sfb; b++) {
            dequant_band(d, ch, d->book[ch][b], d->sf[ch][b], swb[b], swb[b + 1]);
        }
        for (int i = swb[ics->max_sfb]; i < 1024; i++) d->coef[ch][i] = 0.0;
    }
}

static void deinterleave_short(glint_aac_dec_t *d, int ch) {
    const aac_ics_t *ics = &d->ics[ch];
    if (ics->window_sequence != 2) return;
    double *nat = d->tmp_nat;
    memset(nat, 0, sizeof(d->tmp_nat));
    const uint16_t *swb = kSwbOffsetShort[d->sr_index];
    int k = 0, wbase = 0;
    for (int g = 0; g < ics->num_window_groups; g++) {
        for (int b = 0; b < ics->max_sfb; b++) {
            for (int w = 0; w < ics->group_len[g]; w++) {
                double *dst = nat + 128 * (wbase + w);
                for (int i = swb[b]; i < swb[b + 1] && i < 128 && k < 1024; i++) {
                    dst[i] = d->coef[ch][k++];
                }
            }
        }
        wbase += ics->group_len[g];
    }
    memcpy(d->coef[ch], nat, sizeof(d->tmp_nat));
}

static void apply_tns(glint_aac_dec_t *d, int ch) {
    const aac_ics_t *ics = &d->ics[ch];
    const bool is_short = (ics->window_sequence == 2);
    const uint16_t *swb = is_short ? kSwbOffsetShort[d->sr_index] : kSwbOffsetLong[d->sr_index];
    const int num_swb = is_short ? kNumSwbShort[d->sr_index] : kNumSwbLong[d->sr_index];
    int mmm = is_short ? kTnsMaxBandsShort[d->sr_index] : kTnsMaxBandsLong[d->sr_index];
    if (mmm > ics->max_sfb) mmm = ics->max_sfb;
    if (mmm > num_swb) mmm = num_swb;
    const int n_win = is_short ? 8 : 1;
    for (int w = 0; w < n_win; w++) {
        int bottom = num_swb;
        double *spec = d->coef[ch] + (is_short ? 128 * w : 0);
        for (int f = 0; f < d->tns_nf[ch][w]; f++) {
            const aac_tns_filter_t *t = &d->tns[ch][w][f];
            const int top = bottom;
            bottom = top - t->length;
            if (bottom < 0) bottom = 0;
            if (t->order == 0) continue;
            int start = swb[bottom < mmm ? bottom : mmm];
            int end = swb[top < mmm ? top : mmm];
            if (end <= start) continue;
            const int inc = t->direction ? -1 : 1;
            int i = t->direction ? end - 1 : start;
            double hist[13];
            memset(hist, 0, sizeof(hist));
            for (int k = 0; k < end - start; k++, i += inc) {
                double y = spec[i];
                int hmax = k < t->order ? k : t->order;
                for (int j = 1; j <= hmax; j++) y -= t->lpc[j] * hist[j - 1];
                for (int j = t->order - 1; j > 0; j--) hist[j] = hist[j - 1];
                hist[0] = y;
                spec[i] = y;
            }
        }
    }
}

static void imdct_channel(glint_aac_dec_t *d, int ch, float *out) {
    const aac_ics_t *ics = &d->ics[ch];
    double *time = d->tmp_time;
    const int cur = ics->window_shape;
    const int prv = d->prev_window_shape[ch];

    if (ics->window_sequence != 2) {
        double *x = d->tmp_x;
        imdct_plan_run(&g_imdct_long, d->coef[ch], x, d->tmp_re, d->tmp_im, d->tmp_u);
        int seq = ics->window_sequence;
        for (int n = 0; n < 2048; n++) {
            double w;
            if (n < 1024) {
                if (seq == 3) {
                    if (n < 448) w = 0.0;
                    else if (n < 576) w = g_win_short[prv][n - 448];
                    else w = 1.0;
                } else {
                    w = g_win_long[prv][n];
                }
            } else {
                if (seq == 1) {
                    int m = n - 1024;
                    if (m < 448) w = 1.0;
                    else if (m < 576) w = g_win_short[cur][575 - m];
                    else w = 0.0;
                } else {
                    w = g_win_long[cur][2047 - n];
                }
            }
            time[n] = x[n] * w;
        }
    } else {
        memset(time, 0, sizeof(d->tmp_time));
        for (int w = 0; w < 8; w++) {
            double xs[256], ss[256];
            imdct_plan_run(&g_imdct_short, d->coef[ch] + 128 * w, xs,
                           d->tmp_re, d->tmp_im, d->tmp_u);
            const int lsh = (w == 0) ? prv : cur;
            for (int n = 0; n < 256; n++) {
                ss[n] = xs[n] * (n < 128 ? g_win_short[lsh][n] : g_win_short[cur][255 - n]);
            }
            int base = 448 + 128 * w;
            for (int n = 0; n < 256; n++) time[base + n] += ss[n];
        }
    }

    const double norm = 1.0 / 32768.0;
    for (int n = 0; n < 1024; n++) {
        double s = (time[n] + d->overlap[ch][n]) * norm;
        out[n] = isfinite(s) ? (float)s : 0.0f;
    }
    for (int n = 0; n < 1024; n++) {
        d->overlap[ch][n] = isfinite(time[1024 + n]) ? time[1024 + n] : 0.0;
    }
    d->prev_window_shape[ch] = cur;
}

int glint_aac_decode_raw(glint_aac_dec_t *d, const uint8_t *raw, size_t raw_len,
                         int sr_index, int channels, float *out_pcm) {
    if (!d || !raw || raw_len == 0 || !out_pcm) return -1;
    if (sr_index < 0 || sr_index >= kNumSampleRates) return -1;
    if (channels < 1 || channels > 2) return -1;

    d->sr_index = sr_index;
    d->channels = channels;
    d->ms_mask_present = 0;
    d->is_cpe_common = 0;
    d->is_cpe_ms = 0;

    bit_reader_t br = { .data = raw, .len = raw_len, .pos = 0, .overrun = false };
    int decoded_ch = 0;

    for (;;) {
        if (br.overrun || br_left(&br) < 3) break;
        int id = (int)br_get(&br, 3);
        if (id == 7) break; /* ID_END */
        if (id == 0 || id == 1) { /* SCE / CPE */
            const bool cpe = (id == 1);
            const int nch = cpe ? 2 : 1;
            (void)br_get(&br, 4); /* element_instance_tag */
            bool common = cpe ? (br_get1(&br) != 0) : false;

            aac_ics_t shared_ics;
            memset(&shared_ics, 0, sizeof(shared_ics));
            if (cpe && common) {
                if (parse_ics_info(&br, &shared_ics, d->sr_index) < 0) return -2;
                d->ms_mask_present = (int)br_get(&br, 2);
                d->ics[0] = shared_ics;
                d->ics[1] = shared_ics;
                int ms_nbands = (shared_ics.window_sequence == 2)
                                    ? shared_ics.num_window_groups * shared_ics.max_sfb
                                    : shared_ics.max_sfb;
                if (ms_nbands > 8 * 52) return -2;
                if (d->ms_mask_present == 1) {
                    for (int b = 0; b < ms_nbands; b++) d->ms_used[b] = (uint8_t)br_get1(&br);
                } else if (d->ms_mask_present == 2) {
                    for (int b = 0; b < ms_nbands; b++) d->ms_used[b] = 1;
                }
            } else {
                d->ms_mask_present = 0;
            }

            for (int c = 0; c < nch; c++) {
                int ch = decoded_ch + c;
                if (ch > 1) return -2;
                aac_ics_t *ics = &d->ics[ch];
                int global_gain = (int)br_get(&br, 8);
                if (!(cpe && common)) {
                    if (parse_ics_info(&br, ics, d->sr_index) < 0) return -2;
                }
                int nbands = (ics->window_sequence == 2)
                                 ? ics->num_window_groups * ics->max_sfb
                                 : ics->max_sfb;
                if (nbands > 8 * 52) return -2;

                /* section_data */
                int sect_bits = (ics->window_sequence == 2) ? 3 : 5;
                int sect_esc = (ics->window_sequence == 2) ? 7 : 31;
                int b_idx = 0;
                for (int g = 0; g < ics->num_window_groups; g++) {
                    int filled = 0;
                    while (filled < ics->max_sfb) {
                        int cb = (int)br_get(&br, 4);
                        if (cb == 12) return -2;
                        int len_sect = 0, inc = 0;
                        do {
                            inc = (int)br_get(&br, sect_bits);
                            len_sect += inc;
                            if (br.overrun) return -3;
                        } while (inc == sect_esc);
                        if (len_sect == 0 || filled + len_sect > ics->max_sfb) return -2;
                        for (int i = 0; i < len_sect; i++) d->book[ch][b_idx + i] = cb;
                        b_idx += len_sect;
                        filled += len_sect;
                    }
                }

                /* scale_factor_data */
                int scale = global_gain;
                int is_pos = 0;
                int noise_nrg = global_gain - 90;
                bool first_noise = true;
                for (int b = 0; b < nbands; b++) {
                    int bk = d->book[ch][b];
                    if (bk == 0) {
                        d->sf[ch][b] = 0;
                        continue;
                    }
                    if (bk == 14 || bk == 15) {
                        int idx = huff_decode(&g_scf, &br);
                        if (idx < 0) return -3;
                        is_pos += idx - 60;
                        d->sf[ch][b] = is_pos;
                    } else if (bk == 13) {
                        if (first_noise) {
                            first_noise = false;
                            noise_nrg += (int)br_get(&br, 9) - 256;
                        } else {
                            int idx = huff_decode(&g_scf, &br);
                            if (idx < 0) return -3;
                            noise_nrg += idx - 60;
                        }
                        d->sf[ch][b] = noise_nrg;
                    } else {
                        int idx = huff_decode(&g_scf, &br);
                        if (idx < 0) return -3;
                        scale += idx - 60;
                        d->sf[ch][b] = scale;
                    }
                }

                /* pulse / tns / gain */
                if (br_get1(&br)) return -2; /* pulse_data_present */
                int tns_present = br_get1(&br);
                memset(d->tns_nf[ch], 0, sizeof(d->tns_nf[ch]));
                if (tns_present) {
                    int n_win = (ics->window_sequence == 2) ? 8 : 1;
                    for (int w = 0; w < n_win; w++) {
                        int n_filt = (int)br_get(&br, ics->window_sequence == 2 ? 1 : 2);
                        int coef_res = n_filt ? br_get1(&br) : 0;
                        for (int fi = 0; fi < n_filt; fi++) {
                            int length = (int)br_get(&br, ics->window_sequence == 2 ? 4 : 6);
                            int order = (int)br_get(&br, ics->window_sequence == 2 ? 3 : 5);
                            int order_cap = (ics->window_sequence == 2) ? 7 : 12;
                            if (order > order_cap) order = order_cap;
                            int direction = 0, compress = 0;
                            double lpc[13];
                            memset(lpc, 0, sizeof(lpc));
                            lpc[0] = 1.0;
                            if (order) {
                                direction = br_get1(&br);
                                compress = br_get1(&br);
                                int res = coef_res + 3;
                                int nbits = res - compress;
                                const double half = (double)(1 << (res - 1));
                                const double iq_p = (half - 0.5) / (M_PI / 2.0);
                                const double iq_n = (half + 0.5) / (M_PI / 2.0);
                                double parc[13];
                                for (int m = 0; m < order; m++) {
                                    int rval = (int)br_get(&br, nbits);
                                    int sign = 1 << (nbits - 1);
                                    if (rval & sign) rval -= (sign << 1);
                                    parc[m] = sin((double)rval / (rval >= 0 ? iq_p : iq_n));
                                }
                                for (int m = 1; m <= order; m++) {
                                    double kc = parc[m - 1];
                                    double tmp[13];
                                    memcpy(tmp, lpc, sizeof(tmp));
                                    for (int j = 1; j < m; j++) lpc[j] = tmp[j] + kc * tmp[m - j];
                                    lpc[m] = kc;
                                }
                            }
                            if (fi < 3) {
                                aac_tns_filter_t *tf = &d->tns[ch][w][fi];
                                tf->length = length;
                                tf->order = order;
                                tf->direction = direction;
                                memcpy(tf->lpc, lpc, sizeof(lpc));
                                d->tns_nf[ch][w] = fi + 1;
                            }
                        }
                    }
                }
                if (br_get1(&br)) return -2; /* gain_control_data_present */

                /* spectral_data */
                memset(d->coef[ch], 0, sizeof(d->coef[ch]));
                const uint16_t *swb = (ics->window_sequence == 2)
                                          ? kSwbOffsetShort[d->sr_index]
                                          : kSwbOffsetLong[d->sr_index];
                int k = 0;
                for (int b = 0; b < nbands; b++) {
                    int bk = d->book[ch][b];
                    int width;
                    if (ics->window_sequence == 2) {
                        int bb = b % ics->max_sfb;
                        int g = b / ics->max_sfb;
                        width = (int)(swb[bb + 1] - swb[bb]) * ics->group_len[g];
                    } else {
                        width = (int)(swb[b + 1] - swb[b]);
                    }
                    if (bk == 0 || bk >= 12) {
                        k += width;
                        continue;
                    }
                    int dim = kBookDim[bk - 1];
                    int lav = kBookLav[bk - 1];
                    bool sgn = (kBookSigned[bk - 1] != 0);
                    int end = k + width;
                    for (int i = k; i < end; i += dim) {
                        if (br.overrun) return -3;
                        int idx = huff_decode(&g_spec[bk - 1], &br);
                        if (idx < 0) return -3;
                        int vals[4];
                        if (sgn) {
                            int t = idx;
                            for (int j = dim - 1; j >= 0; j--) {
                                vals[j] = t % (2 * lav + 1) - lav;
                                t /= (2 * lav + 1);
                            }
                        } else {
                            int t = idx;
                            int base = (bk == 11) ? 17 : (lav + 1);
                            for (int j = dim - 1; j >= 0; j--) {
                                vals[j] = t % base;
                                t /= base;
                            }
                            for (int j = 0; j < dim; j++) {
                                if (vals[j] != 0 && br_get1(&br)) vals[j] = -vals[j];
                            }
                            if (bk == 11) {
                                for (int j = 0; j < dim; j++) {
                                    if (vals[j] == 16 || vals[j] == -16) {
                                        int n1 = 0;
                                        while (br_get1(&br) && n1 < 20) n1++;
                                        int mant = (int)br_get(&br, n1 + 4);
                                        int a = (1 << (n1 + 4)) + mant;
                                        vals[j] = vals[j] < 0 ? -a : a;
                                    }
                                }
                            }
                        }
                        for (int j = 0; j < dim && i + j < end && i + j < 1024; j++) {
                            d->coef[ch][i + j] = (double)vals[j];
                        }
                    }
                    k = end;
                }
            }

            if (br.overrun) return -3;
            d->is_cpe_common = (cpe && common) ? 1 : 0;
            d->is_cpe_ms = (cpe && common && d->ms_mask_present) ? 1 : 0;
            decoded_ch += nch;
        } else if (id == 4) { /* ID_DSE: data stream element - skip */
            (void)br_get(&br, 4);
            int align = br_get1(&br);
            int cnt = (int)br_get(&br, 8);
            if (cnt == 255) cnt += (int)br_get(&br, 8);
            if (align) br_byte_align(&br);
            for (int i = 0; i < cnt && !br.overrun; i++) (void)br_get(&br, 8);
        } else if (id == 6) { /* ID_FIL: fill element - skip */
            int cnt = (int)br_get(&br, 4);
            if (cnt == 15) cnt += (int)br_get(&br, 8) - 1;
            for (int i = 0; i < cnt && !br.overrun; i++) (void)br_get(&br, 8);
        } else {
            return -2;
        }
    }

    if (decoded_ch == 0) return -2;
    int oc = decoded_ch < d->channels ? decoded_ch : d->channels;
    if (oc > 2) oc = 2;

    for (int ch = 0; ch < oc; ch++) inverse_quant(d, ch);

    if (oc == 2 && d->is_cpe_common) {
        const aac_ics_t *ics = &d->ics[0];
        const uint16_t *swb = (ics->window_sequence == 2)
                                  ? kSwbOffsetShort[d->sr_index]
                                  : kSwbOffsetLong[d->sr_index];
        int nbands = (ics->window_sequence == 2)
                         ? ics->num_window_groups * ics->max_sfb
                         : ics->max_sfb;
        int k = 0;
        for (int b = 0; b < nbands; b++) {
            int width;
            if (ics->window_sequence == 2) {
                int g = b / ics->max_sfb;
                int bb = b % ics->max_sfb;
                width = (int)(swb[bb + 1] - swb[bb]) * ics->group_len[g];
            } else {
                width = (int)(swb[b + 1] - swb[b]);
            }
            int rbook = d->book[1][b];
            bool is_band = (rbook == 14 || rbook == 15);
            if (d->is_cpe_ms && d->ms_used[b] && !is_band) {
                for (int i = k; i < k + width && i < 1024; i++) {
                    double m = d->coef[0][i], s = d->coef[1][i];
                    d->coef[0][i] = m + s;
                    d->coef[1][i] = m - s;
                }
            }
            if (is_band) {
                int is_pos = d->sf[1][b];
                if (is_pos < -200) is_pos = -200;
                if (is_pos > 200) is_pos = 200;
                double sign = (rbook == 15) ? 1.0 : -1.0;
                if (d->is_cpe_ms && d->ms_mask_present && d->ms_used[b]) sign = -sign;
                double scale = sign * pow(2.0, 0.25 * (double)is_pos);
                for (int i = k; i < k + width && i < 1024; i++) {
                    d->coef[1][i] = scale * d->coef[0][i];
                }
            }
            k += width;
        }
    }

    for (int ch = 0; ch < oc; ch++) {
        deinterleave_short(d, ch);
        apply_tns(d, ch);
    }

    for (int ch = 0; ch < oc; ch++) imdct_channel(d, ch, d->tmp_ch_pcm[ch]);

    if (d->channels == 2 && oc == 1) {
        for (int n = 0; n < 1024; n++) {
            out_pcm[n * 2] = d->tmp_ch_pcm[0][n];
            out_pcm[n * 2 + 1] = d->tmp_ch_pcm[0][n];
        }
    } else {
        for (int n = 0; n < 1024; n++) {
            for (int ch = 0; ch < oc; ch++) {
                out_pcm[n * oc + ch] = d->tmp_ch_pcm[ch][n];
            }
        }
    }
    return 1024;
}
