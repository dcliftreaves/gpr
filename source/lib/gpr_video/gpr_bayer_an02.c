/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_bayer_anscombe.h"
#include "gpr_gvid.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <pthread.h>
#define GPR_AN02_PTHREADS 1
#endif

#define AN02_VERSION 1U
#define AN02_MAX_LEVELS 3U
#define AN02_FP_SCALE 16.0
#define AN02_INV_FP_SCALE (1.0 / 16.0)
#define AN02_ESCAPE_UNARY 20U
#define AN02_ESCAPE_BITS 28U

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_f32_le(uint8_t *p, float f) {
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    put_u32_le(p, u);
}

static float get_f32_le(const uint8_t *p) {
    uint32_t u = get_u32_le(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static int valid_dims(uint32_t w, uint32_t h, uint32_t bits) {
    if (w < 4 || h < 4 || (w & 1U) || (h & 1U)) return 0;
    if (w > GPR_GVID_MAX_DIMENSION || h > GPR_GVID_MAX_DIMENSION) return 0;
    if ((uint64_t)w * (uint64_t)h > GPR_GVID_MAX_PIXELS) return 0;
    if (bits != 12 && bits != 14 && bits != 16) return 0;
    return 1;
}

static int params_valid(const gpr_anscombe_params *p, uint32_t sample_bits) {
    if (!p) return 0;
    uint32_t max_val = (sample_bits == 16) ? 65535U : ((1U << sample_bits) - 1U);
    if (p->black_level >= p->white_level || p->white_level > max_val) return 0;
    if (!isfinite(p->gain_alpha) || p->gain_alpha <= 0.0f || p->gain_alpha > 1e6f) return 0;
    if (!isfinite(p->read_sigma) || p->read_sigma <= 0.0f || p->read_sigma > 1e6f) return 0;
    if (!isfinite(p->step_sigma) || p->step_sigma < 0.05f || p->step_sigma > 4.0f) return 0;
    return 1;
}

static unsigned choose_levels(uint32_t pw, uint32_t ph) {
    unsigned lv = 0;
    uint32_t cw = pw, ch = ph;
    while (lv < AN02_MAX_LEVELS && cw >= 4U && ch >= 4U) {
        cw = (cw + 1U) >> 1;
        ch = (ch + 1U) >> 1;
        lv++;
    }
    return lv;
}

size_t gpr_bayer_an02_max_bytes(uint32_t width, uint32_t height, uint32_t sample_bits) {
    if (!valid_dims(width, height, sample_bits)) return 0;
    uint64_t pixels = (uint64_t)width * (uint64_t)height;
    uint64_t worst_bits = pixels * (AN02_ESCAPE_UNARY + AN02_ESCAPE_BITS + 4ULL) + 1024ULL;
    return (size_t)GPR_BAYER_AN02_HEADER_BYTES + (size_t)((worst_bits + 7ULL) / 8ULL) + 128U;
}

/* ---- Bitstream Writer & Reader ---- */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    uint64_t bitbuf;
    unsigned nbits;
    int overflow;
} an02_writer;

static inline void bw_flush(an02_writer *w) {
    while (w->nbits >= 8U) {
        if (w->pos >= w->cap) { w->overflow = 1; return; }
        w->nbits -= 8U;
        w->buf[w->pos++] = (uint8_t)(w->bitbuf >> w->nbits);
    }
}

static inline void bw_put(an02_writer *w, uint32_t val, unsigned n) {
    if (n == 0) return;
    uint64_t mask = (n == 32U) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
    w->bitbuf = (w->bitbuf << n) | ((uint64_t)val & mask);
    w->nbits += n;
    if (w->nbits >= 32U) bw_flush(w);
}

static inline void bw_finish(an02_writer *w) {
    bw_flush(w);
    if (w->nbits > 0U) {
        if (w->pos >= w->cap) { w->overflow = 1; return; }
        w->buf[w->pos++] = (uint8_t)(w->bitbuf << (8U - w->nbits));
        w->nbits = 0U;
    }
}

static inline void bw_put_gr(an02_writer *w, uint32_t u, unsigned k) {
    uint32_t q = u >> k;
    if (q < AN02_ESCAPE_UNARY) {
        if (q > 0U) bw_put(w, (1U << q) - 1U, q);
        bw_put(w, 0U, 1U);
        if (k > 0U) bw_put(w, u & ((1U << k) - 1U), k);
    } else {
        bw_put(w, (1U << AN02_ESCAPE_UNARY) - 1U, AN02_ESCAPE_UNARY);
        bw_put(w, u, AN02_ESCAPE_BITS);
    }
}

typedef struct {
    const uint8_t *buf;
    size_t size;
    size_t pos;
    uint64_t bitbuf;
    unsigned nbits;
    int corrupt;
} an02_reader;

static inline void br_fill(an02_reader *r) {
    while (r->nbits <= 56U && r->pos < r->size) {
        r->bitbuf = (r->bitbuf << 8) | r->buf[r->pos++];
        r->nbits += 8U;
    }
}

static inline uint32_t br_get(an02_reader *r, unsigned n) {
    if (n == 0U) return 0U;
    if (r->nbits < n) br_fill(r);
    if (r->nbits < n) { r->corrupt = 1; return 0U; }
    r->nbits -= n;
    uint64_t mask = (n == 32U) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
    return (uint32_t)((r->bitbuf >> r->nbits) & mask);
}

static inline uint32_t br_get_gr(an02_reader *r, unsigned k) {
    uint32_t q = 0U;
    while (q < AN02_ESCAPE_UNARY) {
        if (r->nbits == 0U) br_fill(r);
        if (r->nbits == 0U) { r->corrupt = 1; return 0U; }
        r->nbits--;
        if (((r->bitbuf >> r->nbits) & 1ULL) == 0ULL) {
            uint32_t rem = (k > 0U) ? br_get(r, k) : 0U;
            return (q << k) | rem;
        }
        q++;
    }
    uint32_t val = br_get(r, AN02_ESCAPE_BITS);
    if ((val >> k) < AN02_ESCAPE_UNARY) r->corrupt = 1;
    return val;
}

static inline unsigned rice_k(uint32_t acc, uint32_t cnt) {
    unsigned k = 0U;
    while ((cnt << k) < acc && k < 14U) k++;
    return k;
}

static inline int32_t med_predict(int32_t a, int32_t b, int32_t c) {
    int32_t mn = a < b ? a : b;
    int32_t mx = a > b ? a : b;
    if (c >= mx) return mn;
    if (c <= mn) return mx;
    return a + b - c;
}

static inline uint32_t zigzag_encode(int32_t diff) {
    return (diff >= 0) ? ((uint32_t)diff << 1) : (((uint32_t)(-(int64_t)diff) << 1) - 1U);
}

static inline int32_t zigzag_decode(uint32_t u) {
    return (u & 1U) ? -(int32_t)((u >> 1) + 1U) : (int32_t)(u >> 1);
}

/* ---- Reversible 5/3 LeGall 1D & 2D Lifting Wavelet (Arbitrary Even/Odd N >= 2) ---- */

static inline int32_t sym_div4(int32_t sum) {
    return (sum >= 0) ? ((sum + 2) >> 2) : -((-sum + 2) >> 2);
}

static void dwt53_1d_fwd(int32_t *line, uint32_t n, int32_t *tmp) {
    if (n < 2U) return;
    const uint32_t nl = (n + 1U) >> 1;
    const uint32_t nh = n >> 1;
    int32_t *s = tmp;
    int32_t *d = tmp + nl;

    for (uint32_t i = 0; i < nh; ++i) {
        int32_t el = line[2U * i];
        int32_t er = (2U * i + 2U < n) ? line[2U * i + 2U] : el;
        d[i] = line[2U * i + 1U] - ((el + er + (int32_t)(i & 1U)) >> 1);
    }
    for (uint32_t i = 0; i < nl; ++i) {
        int32_t dr = (i < nh) ? d[i] : d[nh - 1U];
        int32_t dl = (i > 0U) ? d[i - 1U] : d[0];
        s[i] = line[2U * i] + sym_div4(dl + dr);
    }
    memcpy(line, tmp, (size_t)n * sizeof(int32_t));
}

static void dwt53_1d_inv(int32_t *line, uint32_t n, int32_t *tmp) {
    if (n < 2U) return;
    const uint32_t nl = (n + 1U) >> 1;
    const uint32_t nh = n >> 1;
    const int32_t *s = line;
    const int32_t *d = line + nl;
    int32_t *e = tmp;
    int32_t *o = tmp + nl;

    for (uint32_t i = 0; i < nl; ++i) {
        int32_t dr = (i < nh) ? d[i] : d[nh - 1U];
        int32_t dl = (i > 0U) ? d[i - 1U] : d[0];
        e[i] = s[i] - sym_div4(dl + dr);
    }
    for (uint32_t i = 0; i < nh; ++i) {
        int32_t el = e[i];
        int32_t er = (i + 1U < nl) ? e[i + 1U] : el;
        o[i] = d[i] + ((el + er + (int32_t)(i & 1U)) >> 1);
    }
    for (uint32_t i = 0; i < nh; ++i) {
        line[2U * i] = e[i];
        line[2U * i + 1U] = o[i];
    }
    if (nl > nh) {
        line[2U * nh] = e[nh];
    }
}

static void dwt53_2d_fwd(int32_t *plane, uint32_t stride, uint32_t pw, uint32_t ph,
                         unsigned levels, int32_t *vbuf) {
    uint32_t cw = pw, ch = ph;

    for (unsigned lv = 0; lv < levels; ++lv) {
        for (uint32_t y = 0; y < ch; ++y) {
            dwt53_1d_fwd(plane + (size_t)y * stride, cw, vbuf);
        }
        if (ch > 1U) {
            const uint32_t nl = (ch + 1U) >> 1;
            const uint32_t nh = ch >> 1;
            for (uint32_t i = 0; i < nh; ++i) {
                const int32_t *r_odd = plane + (size_t)(2U * i + 1U) * stride;
                const int32_t *r_el  = plane + (size_t)(2U * i) * stride;
                const int32_t *r_er  = (i + 1U < nl) ? (plane + (size_t)(2U * i + 2U) * stride) : r_el;
                int32_t *dst_d = vbuf + (size_t)i * cw;
                const int32_t bias = (int32_t)(i & 1U);
                for (uint32_t x = 0; x < cw; ++x) {
                    dst_d[x] = r_odd[x] - ((r_el[x] + r_er[x] + bias) >> 1);
                }
            }
            for (uint32_t i = 0; i < nl; ++i) {
                const int32_t *r_even = plane + (size_t)(2U * i) * stride;
                const int32_t *r_dl = (i > 0U) ? (vbuf + (size_t)(i - 1U) * cw) : vbuf;
                const int32_t *r_dr = (i < nh) ? (vbuf + (size_t)i * cw) : (vbuf + (size_t)(nh - 1U) * cw);
                int32_t *dst_s = plane + (size_t)i * stride;
                for (uint32_t x = 0; x < cw; ++x) {
                    dst_s[x] = r_even[x] + sym_div4(r_dl[x] + r_dr[x]);
                }
            }
            for (uint32_t i = 0; i < nh; ++i) {
                memcpy(plane + (size_t)(nl + i) * stride, vbuf + (size_t)i * cw, (size_t)cw * sizeof(int32_t));
            }
        }
        cw = (cw + 1U) >> 1;
        ch = (ch + 1U) >> 1;
    }
}

static void dwt53_2d_inv(int32_t *plane, uint32_t stride, uint32_t pw, uint32_t ph,
                         unsigned levels, int32_t *vbuf) {
    uint32_t ws[AN02_MAX_LEVELS + 1U], hs[AN02_MAX_LEVELS + 1U];
    ws[0] = pw; hs[0] = ph;
    for (unsigned lv = 0; lv < levels; ++lv) {
        ws[lv + 1U] = (ws[lv] + 1U) >> 1;
        hs[lv + 1U] = (hs[lv] + 1U) >> 1;
    }

    for (int lv = (int)levels - 1; lv >= 0; --lv) {
        uint32_t cw = ws[lv], ch = hs[lv];
        if (ch > 1U) {
            const uint32_t nl = (ch + 1U) >> 1;
            const uint32_t nh = ch >> 1;
            int32_t *vbuf_e = vbuf;
            int32_t *vbuf_o = vbuf + (size_t)nl * cw;
            for (uint32_t i = 0; i < nl; ++i) {
                const int32_t *r_s  = plane + (size_t)i * stride;
                const int32_t *r_dl = (i > 0U) ? (plane + (size_t)(nl + i - 1U) * stride) : (plane + (size_t)nl * stride);
                const int32_t *r_dr = (i < nh) ? (plane + (size_t)(nl + i) * stride) : (plane + (size_t)(nl + nh - 1U) * stride);
                int32_t *dst_e = vbuf_e + (size_t)i * cw;
                for (uint32_t x = 0; x < cw; ++x) {
                    dst_e[x] = r_s[x] - sym_div4(r_dl[x] + r_dr[x]);
                }
            }
            for (uint32_t i = 0; i < nh; ++i) {
                const int32_t *r_d  = plane + (size_t)(nl + i) * stride;
                const int32_t *r_el = vbuf_e + (size_t)i * cw;
                const int32_t *r_er = (i + 1U < nl) ? (vbuf_e + (size_t)(i + 1U) * cw) : r_el;
                int32_t *dst_o = vbuf_o + (size_t)i * cw;
                const int32_t bias = (int32_t)(i & 1U);
                for (uint32_t x = 0; x < cw; ++x) {
                    dst_o[x] = r_d[x] + ((r_el[x] + r_er[x] + bias) >> 1);
                }
            }
            for (uint32_t i = 0; i < nh; ++i) {
                memcpy(plane + (size_t)(2U * i) * stride, vbuf_e + (size_t)i * cw, (size_t)cw * sizeof(int32_t));
                memcpy(plane + (size_t)(2U * i + 1U) * stride, vbuf_o + (size_t)i * cw, (size_t)cw * sizeof(int32_t));
            }
            if (nl > nh) {
                memcpy(plane + (size_t)(2U * nh) * stride, vbuf_e + (size_t)nh * cw, (size_t)cw * sizeof(int32_t));
            }
        }
        for (uint32_t y = 0; y < ch; ++y) {
            dwt53_1d_inv(plane + (size_t)y * stride, cw, vbuf);
        }
    }
}

/* ---- Subband Quantization Parameters ---- */

typedef struct {
    int32_t ll_step;
    int32_t thresh[AN02_MAX_LEVELS][3]; /* [level][0=HL, 1=LH, 2=HH] */
    int32_t step[AN02_MAX_LEVELS][3];
    double  eta_removed_var;
} an02_quant_table;

static void build_quant_table(float step_sigma, unsigned levels, an02_quant_table *qt) {
    /* 1D 5/3 analysis L2 norms: ||h0||^2 = 46/64 = 0.71875, ||h1||^2 = 1.5, ||h0||*||h1|| = 1.03832798.
     * Coarser levels (lv=1,2) have synthesis low-pass gain (1.5^lv) and occupy only 18.75% / 4.69% of
     * samples, so tapering dead-zones by synthesis gain preserves smooth gradients & boundary accuracy
     * while lv=0 (75% of samples) eliminates uncorrelated single-pixel shot noise. */
    const double s_sigma = (double)step_sigma;
    int32_t lls = (int32_t)llround(2.0 * s_sigma);
    qt->ll_step = (lls < 1) ? 1 : lls;

    static const double kThreshMult[AN02_MAX_LEVELS] = { 2.50, 1.15, 0.50 };
    static const double kStepMult[AN02_MAX_LEVELS]   = { 1.85, 0.95, 0.50 };
    static const double kAreaWeight[AN02_MAX_LEVELS] = { 0.75, 0.1875, 0.046875 };

    double ll_norm2 = 1.0;
    double eta_sum = 0.0;
    for (unsigned lv = 0; lv < levels; ++lv) {
        double sig_hl_lh = AN02_FP_SCALE * ll_norm2 * 1.03832798286476;
        double sig_hh    = AN02_FP_SCALE * ll_norm2 * 1.50000000000000;
        double sigs[3]   = { sig_hl_lh, sig_hl_lh, sig_hh };
        for (int b = 0; b < 3; ++b) {
            int32_t th = (int32_t)llround(kThreshMult[lv] * s_sigma * sigs[b]);
            int32_t st = (int32_t)llround(kStepMult[lv]   * s_sigma * sigs[b]);
            qt->thresh[lv][b] = (th < 1) ? 1 : th;
            qt->step[lv][b]   = (st < 1) ? 1 : st;
        }
        double tau = kThreshMult[lv] * s_sigma;
        double nu = erf(tau * 0.7071067811865475) - 0.7978845608028654 * tau * exp(-0.5 * tau * tau);
        if (nu > 0.0) eta_sum += kAreaWeight[lv] * (nu > 1.0 ? 1.0 : nu);
        ll_norm2 *= 0.71875;
    }
    qt->eta_removed_var = eta_sum;
}

/* ---- Subband Entropy Coding (MED+GR for LL, ZRL+GR for Detail Subbands) ---- */

static void encode_ll_subband(an02_writer *bw, int32_t *plane, uint32_t stride,
                              uint32_t ll_w, uint32_t ll_h, int32_t ll_step) {
    const int32_t half = ll_step >> 1;
    uint32_t acc = 8U, cnt = 2U;
    for (uint32_t y = 0; y < ll_h; ++y) {
        int32_t *row = plane + (size_t)y * stride;
        const int32_t *prev = (y > 0U) ? (plane + (size_t)(y - 1U) * stride) : NULL;
        for (uint32_t x = 0; x < ll_w; ++x) {
            int32_t w = row[x];
            int32_t q = (ll_step <= 1) ? w : ((w >= 0) ? ((w + half) / ll_step) : -((-w + half) / ll_step));
            row[x] = q; /* Store quantized q for causal MED prediction */
            int32_t pred = 0;
            if (y == 0U && x == 0U) pred = 0;
            else if (y == 0U) pred = row[x - 1U];
            else if (x == 0U) pred = prev[0];
            else pred = med_predict(row[x - 1U], prev[x], prev[x - 1U]);

            uint32_t u = zigzag_encode(q - pred);
            unsigned k = rice_k(acc, cnt);
            bw_put_gr(bw, u, k);
            acc += u;
            cnt++;
            if (cnt >= 64U) { acc = (acc + 1U) >> 1; cnt >>= 1; }
        }
    }
}

static int decode_ll_subband(an02_reader *br, int32_t *plane, uint32_t stride,
                             uint32_t ll_w, uint32_t ll_h, int32_t ll_step) {
    uint32_t acc = 8U, cnt = 2U;
    for (uint32_t y = 0; y < ll_h; ++y) {
        int32_t *row = plane + (size_t)y * stride;
        const int32_t *prev = (y > 0U) ? (plane + (size_t)(y - 1U) * stride) : NULL;
        for (uint32_t x = 0; x < ll_w; ++x) {
            int32_t pred = 0;
            if (y == 0U && x == 0U) pred = 0;
            else if (y == 0U) pred = row[x - 1U];
            else if (x == 0U) pred = prev[0];
            else pred = med_predict(row[x - 1U], prev[x], prev[x - 1U]);

            unsigned k = rice_k(acc, cnt);
            uint32_t u = br_get_gr(br, k);
            if (br->corrupt) return GPR_AN_CORRUPT;
            int32_t q = pred + zigzag_decode(u);
            if (q < -1048576 || q > 1048576) return GPR_AN_CORRUPT;
            row[x] = q;
            acc += u;
            cnt++;
            if (cnt >= 64U) { acc = (acc + 1U) >> 1; cnt >>= 1; }
        }
    }
    if (ll_step > 1) {
        for (uint32_t y = 0; y < ll_h; ++y) {
            int32_t *row = plane + (size_t)y * stride;
            for (uint32_t x = 0; x < ll_w; ++x) row[x] *= ll_step;
        }
    }
    return GPR_AN_OK;
}

static void encode_detail_subband(an02_writer *bw, const int32_t *plane, uint32_t stride,
                                  uint32_t x0, uint32_t y0, uint32_t bw_w, uint32_t bh_h,
                                  int32_t thresh, int32_t step) {
    if (bw_w == 0U || bh_h == 0U) return;
    uint32_t run_acc = 16U, run_cnt = 2U;
    uint32_t val_acc = 4U,  val_cnt = 2U;
    uint32_t run = 0U;

    for (uint32_t y = 0; y < bh_h; ++y) {
        const int32_t *row = plane + (size_t)(y0 + y) * stride + x0;
        for (uint32_t x = 0; x < bw_w; ++x) {
            int32_t w = row[x];
            int32_t aw = (w >= 0) ? w : -w;
            if (aw < thresh) {
                run++;
            } else {
                unsigned kr = rice_k(run_acc, run_cnt);
                bw_put_gr(bw, run, kr);
                run_acc += run; run_cnt++;
                if (run_cnt >= 64U) { run_acc = (run_acc + 1U) >> 1; run_cnt >>= 1; }
                run = 0U;

                uint32_t mag_m1 = (uint32_t)((aw - thresh) / step);
                uint32_t u = (w >= 0) ? (mag_m1 << 1) : ((mag_m1 << 1) | 1U);
                unsigned kv = rice_k(val_acc, val_cnt);
                bw_put_gr(bw, u, kv);
                val_acc += u; val_cnt++;
                if (val_cnt >= 64U) { val_acc = (val_acc + 1U) >> 1; val_cnt >>= 1; }
            }
        }
    }
    if (run > 0U) {
        unsigned kr = rice_k(run_acc, run_cnt);
        bw_put_gr(bw, run, kr);
    }
}

static int decode_detail_subband(an02_reader *br, int32_t *plane, uint32_t stride,
                                 uint32_t x0, uint32_t y0, uint32_t bw_w, uint32_t bh_h,
                                 int32_t thresh, int32_t step) {
    const uint64_t total = (uint64_t)bw_w * (uint64_t)bh_h;
    if (total == 0ULL) return GPR_AN_OK;
    const int32_t bias = (step * 3) >> 3;
    uint32_t run_acc = 16U, run_cnt = 2U;
    uint32_t val_acc = 4U,  val_cnt = 2U;
    uint64_t idx = 0ULL;

    while (idx < total) {
        unsigned kr = rice_k(run_acc, run_cnt);
        uint32_t run = br_get_gr(br, kr);
        if (br->corrupt || (uint64_t)run > total - idx) return GPR_AN_CORRUPT;
        idx += (uint64_t)run;
        run_acc += run; run_cnt++;
        if (run_cnt >= 64U) { run_acc = (run_acc + 1U) >> 1; run_cnt >>= 1; }

        if (idx < total) {
            unsigned kv = rice_k(val_acc, val_cnt);
            uint32_t u = br_get_gr(br, kv);
            if (br->corrupt || u > (1U << 22)) return GPR_AN_CORRUPT;
            val_acc += u; val_cnt++;
            if (val_cnt >= 64U) { val_acc = (val_acc + 1U) >> 1; val_cnt >>= 1; }

            int32_t mag_m1 = (int32_t)(u >> 1);
            int32_t aw_hat = thresh + mag_m1 * step + bias;
            int32_t w_hat = (u & 1U) ? -aw_hat : aw_hat;
            uint32_t py = (uint32_t)(idx / bw_w);
            uint32_t px = (uint32_t)(idx % bw_w);
            plane[(size_t)(y0 + py) * stride + (x0 + px)] = w_hat;
            idx++;
        }
    }
    return GPR_AN_OK;
}

/* ---- Parallel 4-CFA-Plane Workers ---- */

typedef struct {
    const uint16_t *src_pixels;
    uint16_t *dst_pixels;
    const int32_t *fwd_lut;
    const uint16_t *inv_lut;
    int32_t inv_lut_min;
    int32_t inv_lut_max;
    uint32_t width;
    uint32_t height;
    uint32_t sample_bits;
    unsigned levels;
    unsigned phase;
    int32_t z_offset;
    an02_quant_table qt;
    int32_t *work_buf;
    uint8_t *out_buf;
    size_t out_cap;
    size_t out_size;
    const uint8_t *in_buf;
    size_t in_size;
    int status;
} an02_plane_task;

#if defined(GPR_AN02_PTHREADS)
static pthread_mutex_t g_an02_ws_mu = PTHREAD_MUTEX_INITIALIZER;
static int32_t *g_an02_ws_ptr = NULL;
static size_t g_an02_ws_cap_ints = 0;
static int g_an02_ws_in_use = 0;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((destructor))
static void an02_free_cached_workspace(void) {
    free(g_an02_ws_ptr);
    g_an02_ws_ptr = NULL;
    g_an02_ws_cap_ints = 0;
}
#endif

static int32_t *acquire_an02_workspace(size_t total_ints, int *out_cached) {
    *out_cached = 0;
    pthread_mutex_lock(&g_an02_ws_mu);
    if (!g_an02_ws_in_use) {
        if (total_ints > g_an02_ws_cap_ints) {
            int32_t *nb = (int32_t *)realloc(g_an02_ws_ptr, total_ints * sizeof(int32_t));
            if (!nb) {
                pthread_mutex_unlock(&g_an02_ws_mu);
                return NULL;
            }
            g_an02_ws_ptr = nb;
            g_an02_ws_cap_ints = total_ints;
        }
        g_an02_ws_in_use = 1;
        *out_cached = 1;
        int32_t *ret = g_an02_ws_ptr;
        pthread_mutex_unlock(&g_an02_ws_mu);
        return ret;
    }
    pthread_mutex_unlock(&g_an02_ws_mu);
    return (int32_t *)malloc(total_ints * sizeof(int32_t));
}

static void release_an02_workspace(int32_t *ws, int is_cached) {
    if (!ws) return;
    if (is_cached) {
        pthread_mutex_lock(&g_an02_ws_mu);
        g_an02_ws_in_use = 0;
        pthread_mutex_unlock(&g_an02_ws_mu);
    } else {
        free(ws);
    }
}
#else
static int32_t *acquire_an02_workspace(size_t total_ints, int *out_cached) {
    *out_cached = 0;
    return (int32_t *)malloc(total_ints * sizeof(int32_t));
}
static void release_an02_workspace(int32_t *ws, int is_cached) {
    (void)is_cached;
    free(ws);
}
#endif

static void *encode_an02_plane_worker(void *arg) {
    an02_plane_task *t = (an02_plane_task *)arg;
    const uint32_t mask = (t->sample_bits == 16) ? 0xFFFFU : ((1U << t->sample_bits) - 1U);
    const uint32_t py0 = (t->phase >> 1) & 1U;
    const uint32_t px0 = t->phase & 1U;
    const uint32_t pw = t->width >> 1;
    const uint32_t ph = t->height >> 1;

    int32_t *plane = t->work_buf;
    int32_t *scratch = plane + (size_t)pw * ph;

    for (uint32_t y = 0; y < ph; ++y) {
        const uint16_t *srow = t->src_pixels + (size_t)(2U * y + py0) * t->width + px0;
        int32_t *drow = plane + (size_t)y * pw;
        for (uint32_t x = 0; x < pw; ++x) {
            drow[x] = t->fwd_lut[srow[2U * x] & mask] - t->z_offset;
        }
    }

    dwt53_2d_fwd(plane, pw, pw, ph, t->levels, scratch);

    uint32_t ws[AN02_MAX_LEVELS + 1U], hs[AN02_MAX_LEVELS + 1U];
    ws[0] = pw; hs[0] = ph;
    for (unsigned lv = 0; lv < t->levels; ++lv) {
        ws[lv + 1U] = (ws[lv] + 1U) >> 1;
        hs[lv + 1U] = (hs[lv] + 1U) >> 1;
    }

    an02_writer bw = { t->out_buf, t->out_cap, 0U, 0ULL, 0U, 0 };
    encode_ll_subband(&bw, plane, pw, ws[t->levels], hs[t->levels], t->qt.ll_step);

    for (int lv = (int)t->levels - 1; lv >= 0; --lv) {
        uint32_t cw = ws[lv], ch = hs[lv];
        uint32_t nw = ws[lv + 1], nh = hs[lv + 1];
        uint32_t hw = cw - nw, hh = ch - nh;
        encode_detail_subband(&bw, plane, pw, nw, 0U, hw, nh, t->qt.thresh[lv][0], t->qt.step[lv][0]); /* HL */
        encode_detail_subband(&bw, plane, pw, 0U, nh, nw, hh, t->qt.thresh[lv][1], t->qt.step[lv][1]); /* LH */
        encode_detail_subband(&bw, plane, pw, nw, nh, hw, hh, t->qt.thresh[lv][2], t->qt.step[lv][2]); /* HH */
    }
    bw_finish(&bw);

    if (bw.overflow) {
        t->status = GPR_AN_BUFFER_TOO_SMALL;
        return NULL;
    }
    t->out_size = bw.pos;
    t->status = GPR_AN_OK;
    return NULL;
}

static void *decode_an02_plane_worker(void *arg) {
    an02_plane_task *t = (an02_plane_task *)arg;
    const uint32_t py0 = (t->phase >> 1) & 1U;
    const uint32_t px0 = t->phase & 1U;
    const uint32_t pw = t->width >> 1;
    const uint32_t ph = t->height >> 1;

    int32_t *plane = t->work_buf;
    memset(plane, 0, (size_t)pw * ph * sizeof(int32_t));
    int32_t *scratch = plane + (size_t)pw * ph;

    uint32_t ws[AN02_MAX_LEVELS + 1U], hs[AN02_MAX_LEVELS + 1U];
    ws[0] = pw; hs[0] = ph;
    for (unsigned lv = 0; lv < t->levels; ++lv) {
        ws[lv + 1U] = (ws[lv] + 1U) >> 1;
        hs[lv + 1U] = (hs[lv] + 1U) >> 1;
    }

    an02_reader br = { t->in_buf, t->in_size, 0U, 0ULL, 0U, 0 };
    int rc = decode_ll_subband(&br, plane, pw, ws[t->levels], hs[t->levels], t->qt.ll_step);
    for (int lv = (int)t->levels - 1; lv >= 0 && rc == GPR_AN_OK; --lv) {
        uint32_t cw = ws[lv], ch = hs[lv];
        uint32_t nw = ws[lv + 1], nh = hs[lv + 1];
        uint32_t hw = cw - nw, hh = ch - nh;
        rc = decode_detail_subband(&br, plane, pw, nw, 0U, hw, nh, t->qt.thresh[lv][0], t->qt.step[lv][0]);
        if (rc == GPR_AN_OK)
            rc = decode_detail_subband(&br, plane, pw, 0U, nh, nw, hh, t->qt.thresh[lv][1], t->qt.step[lv][1]);
        if (rc == GPR_AN_OK)
            rc = decode_detail_subband(&br, plane, pw, nw, nh, hw, hh, t->qt.thresh[lv][2], t->qt.step[lv][2]);
    }
    /* Strict canonical zero-padding & exact byte consumption check */
    if (rc == GPR_AN_OK) {
        if (br.corrupt || br.pos != t->in_size || br.nbits >= 8U ||
            (br.nbits > 0U && (br.bitbuf & ((1ULL << br.nbits) - 1ULL)) != 0ULL)) {
            rc = GPR_AN_CORRUPT;
        }
    }
    if (rc != GPR_AN_OK) {
        t->status = rc;
        return NULL;
    }

    dwt53_2d_inv(plane, pw, pw, ph, t->levels, scratch);

    const int32_t lmin = t->inv_lut_min;
    const int32_t lmax = t->inv_lut_max;
    const uint16_t *ilut = t->inv_lut;
    const int32_t z_off = t->z_offset;

    for (uint32_t y = 0; y < ph; ++y) {
        const int32_t *srow = plane + (size_t)y * pw;
        uint16_t *drow = t->dst_pixels + (size_t)(2U * y + py0) * t->width + px0;
        for (uint32_t x = 0; x < pw; ++x) {
            int32_t z_fp = srow[x] + z_off;
            if (z_fp < lmin) z_fp = lmin;
            else if (z_fp > lmax) z_fp = lmax;
            drow[2U * x] = ilut[z_fp - lmin];
        }
    }
    t->status = GPR_AN_OK;
    return NULL;
}

static void run_4_planes(an02_plane_task tasks[4], void *(*fn)(void *)) {
#if defined(GPR_AN02_PTHREADS)
    if ((uint64_t)tasks[0].width * (uint64_t)tasks[0].height >= 16384ULL) {
        pthread_t th[3];
        unsigned spawned = 0;
        for (unsigned i = 0; i < 3; ++i) {
            if (pthread_create(&th[i], NULL, fn, &tasks[i + 1]) == 0) spawned |= (1U << i);
            else fn(&tasks[i + 1]);
        }
        fn(&tasks[0]);
        for (unsigned i = 0; i < 3; ++i) {
            if (spawned & (1U << i)) pthread_join(th[i], NULL);
        }
        return;
    }
#endif
    for (unsigned i = 0; i < 4; ++i) fn(&tasks[i]);
}

int gpr_bayer_an02_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                          uint32_t sample_bits, const gpr_anscombe_params *params,
                          uint8_t *out, size_t out_capacity, size_t *out_size) {
    if (!pixels || !params || !out || !out_size) return GPR_AN_BAD_ARG;
    if (!valid_dims(width, height, sample_bits) || !params_valid(params, sample_bits))
        return GPR_AN_BAD_ARG;
    if (out_capacity <= GPR_BAYER_AN02_HEADER_BYTES + 16U)
        return GPR_AN_BUFFER_TOO_SMALL;

    int32_t stack_fwd_lut[4096];
    const uint32_t lut_len = (1U << sample_bits);
    int32_t *fwd_lut = (lut_len <= 4096U) ? stack_fwd_lut
                                          : (int32_t *)malloc((size_t)lut_len * sizeof(int32_t));
    if (!fwd_lut) return GPR_AN_NOMEM;

    const double alpha = (double)params->gain_alpha;
    const double rsig = (double)params->read_sigma;
    const double c_const = 0.375 * alpha * alpha + rsig * rsig;
    const double z0 = (2.0 / alpha) * sqrt(c_const);

    for (uint32_t r = 0; r < lut_len; ++r) {
        double y = (double)r - (double)params->black_level;
        double z = (y >= 0.0) ? ((2.0 / alpha) * sqrt(alpha * y + c_const)) : (z0 + y / rsig);
        fwd_lut[r] = (int32_t)llround(z * AN02_FP_SCALE);
    }
    const int32_t z_offset = fwd_lut[0];

    const uint32_t pw = width >> 1, ph = height >> 1;
    const uint32_t max_dim = (pw > ph) ? pw : ph;
    const unsigned levels = choose_levels(pw, ph);
    an02_quant_table qt;
    build_quant_table(params->step_sigma, levels, &qt);

    const size_t per_plane_ints = (size_t)pw * ph * 2U + (size_t)max_dim * 2U;
    int ws_cached = 0;
    int32_t *ws_base = acquire_an02_workspace(per_plane_ints * 4U, &ws_cached);
    if (!ws_base) {
        if (fwd_lut != stack_fwd_lut) free(fwd_lut);
        return GPR_AN_NOMEM;
    }

    uint8_t *dst_pay = out + GPR_BAYER_AN02_HEADER_BYTES;
    const size_t full_max = gpr_bayer_an02_max_bytes(width, height, sample_bits);
    uint8_t *scratch_planes = NULL;
    size_t plane_cap = 0;
    if (out_capacity >= full_max) {
        plane_cap = (out_capacity - GPR_BAYER_AN02_HEADER_BYTES) / 4U;
    } else {
        plane_cap = full_max / 4U + 256U;
        scratch_planes = (uint8_t *)malloc(plane_cap * 4U);
        if (!scratch_planes) {
            release_an02_workspace(ws_base, ws_cached);
            if (fwd_lut != stack_fwd_lut) free(fwd_lut);
            return GPR_AN_NOMEM;
        }
    }

    an02_plane_task tasks[4];
    memset(tasks, 0, sizeof(tasks));
    for (unsigned c = 0; c < 4; ++c) {
        tasks[c].src_pixels = pixels;
        tasks[c].fwd_lut = fwd_lut;
        tasks[c].width = width;
        tasks[c].height = height;
        tasks[c].sample_bits = sample_bits;
        tasks[c].levels = levels;
        tasks[c].phase = c;
        tasks[c].z_offset = z_offset;
        tasks[c].qt = qt;
        tasks[c].work_buf = ws_base + c * per_plane_ints;
        tasks[c].out_buf = (scratch_planes ? scratch_planes : dst_pay) + c * plane_cap;
        tasks[c].out_cap = plane_cap;
    }

    run_4_planes(tasks, encode_an02_plane_worker);
    release_an02_workspace(ws_base, ws_cached);
    if (fwd_lut != stack_fwd_lut) free(fwd_lut);

    size_t total_payload = 0;
    for (unsigned c = 0; c < 4; ++c) {
        if (tasks[c].status != GPR_AN_OK) {
            int st = tasks[c].status;
            free(scratch_planes);
            return st;
        }
        total_payload += tasks[c].out_size;
    }
    if (GPR_BAYER_AN02_HEADER_BYTES + total_payload > out_capacity) {
        free(scratch_planes);
        return GPR_AN_BUFFER_TOO_SMALL;
    }

    size_t off = 0;
    for (unsigned c = 0; c < 4; ++c) {
        if (dst_pay + off != tasks[c].out_buf) {
            memmove(dst_pay + off, tasks[c].out_buf, tasks[c].out_size);
        }
        off += tasks[c].out_size;
    }
    free(scratch_planes);

    memset(out, 0, GPR_BAYER_AN02_HEADER_BYTES);
    memcpy(out, GPR_BAYER_AN02_MAGIC, 4);
    out[4] = (uint8_t)AN02_VERSION;
    out[5] = (uint8_t)sample_bits;
    out[6] = (uint8_t)levels;
    out[7] = 0U;
    put_u32_le(out + 8, width);
    put_u32_le(out + 12, height);
    put_u32_le(out + 16, params->black_level);
    put_u32_le(out + 20, params->white_level);
    put_f32_le(out + 24, params->gain_alpha);
    put_f32_le(out + 28, params->read_sigma);
    put_f32_le(out + 32, params->step_sigma);
    put_u32_le(out + 36, (uint32_t)z_offset);
    for (unsigned c = 0; c < 4; ++c) {
        put_u32_le(out + 40 + c * 4U, (uint32_t)tasks[c].out_size);
    }
    uint32_t h_crc = gpr_gvid_crc32(0, out, 56);
    put_u32_le(out + 56, h_crc);
    uint32_t p_crc = gpr_gvid_crc32(0, dst_pay, total_payload);
    put_u32_le(out + 60, p_crc);

    *out_size = GPR_BAYER_AN02_HEADER_BYTES + total_payload;
    return GPR_AN_OK;
}

int gpr_bayer_an02_decode(const uint8_t *in, size_t in_size,
                          uint16_t *out_pixels, uint32_t expected_width,
                          uint32_t expected_height, uint32_t expected_sample_bits) {
    if (!in || !out_pixels) return GPR_AN_BAD_ARG;
    if (!valid_dims(expected_width, expected_height, expected_sample_bits)) return GPR_AN_BAD_ARG;
    if (in_size <= GPR_BAYER_AN02_HEADER_BYTES) return GPR_AN_CORRUPT;
    if (memcmp(in, GPR_BAYER_AN02_MAGIC, 4) != 0) return GPR_AN_CORRUPT;

    if (gpr_gvid_crc32(0, in, 56) != get_u32_le(in + 56)) return GPR_AN_CORRUPT;
    if (in[4] != AN02_VERSION || in[5] != (uint8_t)expected_sample_bits || in[7] != 0U)
        return GPR_AN_CORRUPT;
    unsigned levels = in[6];
    if (levels > AN02_MAX_LEVELS || levels != choose_levels(expected_width >> 1, expected_height >> 1))
        return GPR_AN_CORRUPT;
    if (get_u32_le(in + 8) != expected_width || get_u32_le(in + 12) != expected_height)
        return GPR_AN_CORRUPT;

    gpr_anscombe_params p;
    p.black_level = get_u32_le(in + 16);
    p.white_level = get_u32_le(in + 20);
    p.gain_alpha  = get_f32_le(in + 24);
    p.read_sigma  = get_f32_le(in + 28);
    p.step_sigma  = get_f32_le(in + 32);
    if (!params_valid(&p, expected_sample_bits)) return GPR_AN_CORRUPT;

    int32_t z_offset = (int32_t)get_u32_le(in + 36);
    size_t plane_sz[4];
    size_t sum_sz = 0;
    for (unsigned c = 0; c < 4; ++c) {
        plane_sz[c] = (size_t)get_u32_le(in + 40 + c * 4U);
        if (plane_sz[c] == 0U || plane_sz[c] > in_size - GPR_BAYER_AN02_HEADER_BYTES - sum_sz)
            return GPR_AN_CORRUPT;
        sum_sz += plane_sz[c];
    }
    if (GPR_BAYER_AN02_HEADER_BYTES + sum_sz != in_size) return GPR_AN_CORRUPT;

    const uint8_t *pay = in + GPR_BAYER_AN02_HEADER_BYTES;
    if (gpr_gvid_crc32(0, pay, sum_sz) != get_u32_le(in + 60)) return GPR_AN_CORRUPT;

    an02_quant_table qt;
    build_quant_table(p.step_sigma, levels, &qt);

    /* Build Makitalo-Foi variance-compensated inverse Anscombe LUT over padded fixed-point domain */
    const uint32_t max_val = (expected_sample_bits == 16) ? 65535U : ((1U << expected_sample_bits) - 1U);
    const double alpha = (double)p.gain_alpha;
    const double rsig = (double)p.read_sigma;
    const double c_const = 0.375 * alpha * alpha + rsig * rsig;
    const double z0 = (2.0 / alpha) * sqrt(c_const);

    double y_lo = -(double)p.black_level;
    double y_hi = (double)max_val - (double)p.black_level;
    int32_t z_fp_min = (int32_t)llround((z0 + y_lo / rsig) * AN02_FP_SCALE) - 256;
    int32_t z_fp_max = (int32_t)llround(((2.0 / alpha) * sqrt(alpha * (y_hi > 0.0 ? y_hi : 0.0) + c_const)) * AN02_FP_SCALE) + 256;
    if (z_fp_max <= z_fp_min || (int64_t)z_fp_max - (int64_t)z_fp_min > 2000000LL)
        return GPR_AN_CORRUPT;

    size_t inv_len = (size_t)(z_fp_max - z_fp_min + 1);
    uint16_t *inv_lut = (uint16_t *)malloc(inv_len * sizeof(uint16_t));
    if (!inv_lut) return GPR_AN_NOMEM;

    const double var_bias = 0.25 * alpha * qt.eta_removed_var;
    for (int32_t zf = z_fp_min; zf <= z_fp_max; ++zf) {
        double zh = (double)zf * AN02_INV_FP_SCALE;
        double yh;
        if (zh >= z0) {
            double half_az = 0.5 * alpha * zh;
            yh = (half_az * half_az - c_const) / alpha + var_bias;
        } else {
            yh = (zh - z0) * rsig;
        }
        long long rec = llround(yh + (double)p.black_level);
        if (rec < 0LL) rec = 0LL;
        if (rec > (long long)max_val) rec = (long long)max_val;
        inv_lut[zf - z_fp_min] = (uint16_t)rec;
    }

    const uint32_t pw = expected_width >> 1, ph = expected_height >> 1;
    const uint32_t max_dim = (pw > ph) ? pw : ph;
    const size_t per_plane_ints = (size_t)pw * ph * 2U + (size_t)max_dim * 2U;
    int ws_cached = 0;
    int32_t *ws_base = acquire_an02_workspace(per_plane_ints * 4U, &ws_cached);
    if (!ws_base) {
        free(inv_lut);
        return GPR_AN_NOMEM;
    }

    an02_plane_task tasks[4];
    memset(tasks, 0, sizeof(tasks));
    size_t poff = 0;
    for (unsigned c = 0; c < 4; ++c) {
        tasks[c].dst_pixels = out_pixels;
        tasks[c].inv_lut = inv_lut;
        tasks[c].inv_lut_min = z_fp_min;
        tasks[c].inv_lut_max = z_fp_max;
        tasks[c].width = expected_width;
        tasks[c].height = expected_height;
        tasks[c].sample_bits = expected_sample_bits;
        tasks[c].levels = levels;
        tasks[c].phase = c;
        tasks[c].z_offset = z_offset;
        tasks[c].qt = qt;
        tasks[c].work_buf = ws_base + c * per_plane_ints;
        tasks[c].in_buf = pay + poff;
        tasks[c].in_size = plane_sz[c];
        poff += plane_sz[c];
    }

    run_4_planes(tasks, decode_an02_plane_worker);
    release_an02_workspace(ws_base, ws_cached);
    free(inv_lut);

    for (unsigned c = 0; c < 4; ++c) {
        if (tasks[c].status != GPR_AN_OK) return tasks[c].status;
    }
    return GPR_AN_OK;
}
