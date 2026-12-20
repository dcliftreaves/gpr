/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_bayer_anscombe.h"
#include "gpr_gvid.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <pthread.h>
#define GPR_AN03_PTHREADS 1
#endif
#if (defined(__aarch64__) || defined(_M_ARM64)) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
#include <arm_neon.h>
#define GPR_AN03_NEON 1
#endif

#define AN03_VERSION 1U
#define AN03_VERSION_CAQ 2U
#define AN03_MAX_LEVELS 3U
#define AN03_FP_SCALE 16.0
#define AN03_INV_FP_SCALE (1.0 / 16.0)
#define AN03_ESCAPE_UNARY 20U
#define AN03_ESCAPE_BITS 28U
#define AN03_VTILE_W 128U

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

static int params_valid(const gpr_anscombe_params *p, uint32_t sample_bits) {
    if (!p) return 0;
    uint32_t max_val = (sample_bits == 16) ? 65535U : ((1U << sample_bits) - 1U);
    if (p->black_level >= p->white_level || p->white_level > max_val) return 0;
    if (!isfinite(p->gain_alpha) || p->gain_alpha <= 0.0f || p->gain_alpha > 1e6f) return 0;
    if (!isfinite(p->read_sigma) || p->read_sigma <= 0.0f || p->read_sigma > 1e6f) return 0;
    if (!isfinite(p->step_sigma) || p->step_sigma < 0.05f || p->step_sigma > 4.0f) return 0;
    return 1;
}

static int valid_dims(uint32_t width, uint32_t height, uint32_t sample_bits) {
    if (sample_bits != 12 && sample_bits != 14 && sample_bits != 16) return 0;
    if (width < 4U || height < 4U || (width & 1U) || (height & 1U)) return 0;
    if (width > 32768U || height > 32768U) return 0;
    if ((uint64_t)width * (uint64_t)height > 100000000ULL) return 0;
    return 1;
}

static unsigned choose_levels(uint32_t pw, uint32_t ph) {
    unsigned lv = 0;
    uint32_t cw = pw, ch = ph;
    while (lv < AN03_MAX_LEVELS && cw >= 4U && ch >= 4U) {
        lv++;
        cw = (cw + 1U) >> 1;
        ch = (ch + 1U) >> 1;
    }
    return lv;
}

size_t gpr_bayer_an03_max_bytes(uint32_t width, uint32_t height, uint32_t sample_bits) {
    if (!valid_dims(width, height, sample_bits)) return 0;
    uint64_t pixels = (uint64_t)width * (uint64_t)height;
    uint64_t worst_bits = pixels * (AN03_ESCAPE_UNARY + AN03_ESCAPE_BITS + 6ULL) + 1024ULL;
    return (size_t)GPR_BAYER_AN03_HEADER_BYTES + (size_t)((worst_bits + 7ULL) / 8ULL) + 128U;
}

/* ---- Bitstream Writer & Reader ---- */

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    uint64_t bitbuf;
    unsigned nbits;
    int overflow;
} an03_writer;

static inline void bw_flush(an03_writer *w) {
    while (w->nbits >= 8U) {
        if (w->pos >= w->cap) { w->overflow = 1; return; }
        w->nbits -= 8U;
        w->buf[w->pos++] = (uint8_t)(w->bitbuf >> w->nbits);
    }
}

static inline void bw_put(an03_writer *w, uint32_t val, unsigned n) {
    if (n == 0U) return;
    uint64_t mask = (n == 32U) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
    w->bitbuf = (w->bitbuf << n) | ((uint64_t)val & mask);
    w->nbits += n;
    if (w->nbits >= 32U) bw_flush(w);
}

static inline void bw_finish(an03_writer *w) {
    bw_flush(w);
    if (w->nbits > 0U) {
        if (w->pos >= w->cap) { w->overflow = 1; return; }
        w->buf[w->pos++] = (uint8_t)(w->bitbuf << (8U - w->nbits));
        w->nbits = 0U;
    }
}

static inline void bw_put_gr(an03_writer *w, uint32_t u, unsigned k) {
    uint32_t q = u >> k;
    if (q < AN03_ESCAPE_UNARY) {
        unsigned total = q + 1U + k;
        if (total <= 32U) {
            uint64_t prefix = ((1ULL << q) - 1ULL) << (k + 1U);
            uint64_t rem = (k > 0U) ? ((uint64_t)u & ((1ULL << k) - 1ULL)) : 0ULL;
            w->bitbuf = (w->bitbuf << total) | prefix | rem;
            w->nbits += total;
            if (w->nbits >= 32U) bw_flush(w);
        } else {
            if (q > 0U) bw_put(w, (1U << q) - 1U, q);
            bw_put(w, 0U, 1U);
            if (k > 0U) bw_put(w, u & ((1U << k) - 1U), k);
        }
    } else {
        bw_put(w, (1U << AN03_ESCAPE_UNARY) - 1U, AN03_ESCAPE_UNARY);
        bw_put(w, u, AN03_ESCAPE_BITS);
    }
}

typedef struct {
    const uint8_t *buf;
    size_t size;
    size_t pos;
    uint64_t bitbuf;
    unsigned nbits;
    int corrupt;
} an03_reader;

static inline void br_fill(an03_reader *r) {
    while (r->nbits <= 56U && r->pos < r->size) {
        r->bitbuf = (r->bitbuf << 8) | r->buf[r->pos++];
        r->nbits += 8U;
    }
}

static inline uint32_t br_get(an03_reader *r, unsigned n) {
    if (n == 0U) return 0U;
    if (r->nbits < n) br_fill(r);
    if (r->nbits < n) { r->corrupt = 1; return 0U; }
    r->nbits -= n;
    uint64_t mask = (n == 32U) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
    return (uint32_t)((r->bitbuf >> r->nbits) & mask);
}

static inline uint32_t br_get_gr(an03_reader *r, unsigned k) {
#if defined(__GNUC__) || defined(__clang__)
    if (r->nbits < AN03_ESCAPE_UNARY + 1U) br_fill(r);
    if (r->nbits >= AN03_ESCAPE_UNARY + 1U) {
        uint64_t aligned = r->bitbuf << (64U - r->nbits);
        unsigned q = (aligned == ~0ULL) ? 64U : (unsigned)__builtin_clzll(~aligned);
        if (q < AN03_ESCAPE_UNARY) {
            r->nbits -= (q + 1U);
            uint32_t rem = (k > 0U) ? br_get(r, k) : 0U;
            return (q << k) | rem;
        }
        r->nbits -= AN03_ESCAPE_UNARY;
        uint32_t val = br_get(r, AN03_ESCAPE_BITS);
        if ((val >> k) < AN03_ESCAPE_UNARY) r->corrupt = 1;
        return val;
    }
#endif
    uint32_t q = 0U;
    while (q < AN03_ESCAPE_UNARY) {
        if (r->nbits == 0U) br_fill(r);
        if (r->nbits == 0U) { r->corrupt = 1; return 0U; }
        r->nbits--;
        if (((r->bitbuf >> r->nbits) & 1ULL) == 0ULL) {
            uint32_t rem = (k > 0U) ? br_get(r, k) : 0U;
            return (q << k) | rem;
        }
        q++;
    }
    uint32_t val = br_get(r, AN03_ESCAPE_BITS);
    if ((val >> k) < AN03_ESCAPE_UNARY) r->corrupt = 1;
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

static inline int32_t sym_div4(int32_t sum) {
    return (sum >= 0) ? ((sum + 2) >> 2) : -((-sum + 2) >> 2);
}

#if defined(GPR_AN03_NEON)
static inline int16x8_t neon_sym_div4_s16(int16x8_t sum) {
    int16x8_t abs_s = vabsq_s16(sum);
    int16x8_t q = vshrq_n_s16(vaddq_s16(abs_s, vdupq_n_s16(2)), 2);
    return vbslq_s16(vcltzq_s16(sum), vnegq_s16(q), q);
}
#endif

/* ---- 2D Reversible 5/3 LeGall Lifting (int16 fast path + int32 fallback) ---- */

static void dwt53_1d_fwd_to_s16(const int16_t *src, uint32_t n, int16_t *dst) {
    if (n < 2U) {
        if (n == 1U && dst != src) dst[0] = src[0];
        return;
    }
    const uint32_t nl = (n + 1U) >> 1;
    const uint32_t nh = n >> 1;
    int16_t *s = dst;
    int16_t *d = dst + nl;

    uint32_t i = 0;
#if defined(GPR_AN03_NEON)
    const int16x8_t vbias = { 0, 1, 0, 1, 0, 1, 0, 1 };
    for (; i + 8U < nh; i += 8U) {
        int16x8x2_t p0 = vld2q_s16(src + 2U * i);
        int16x8_t el = p0.val[0], od = p0.val[1];
        int16x8_t er = vsetq_lane_s16(src[2U * i + 16U], vextq_s16(el, el, 1), 7);
        vst1q_s16(d + i, vsubq_s16(od, vshrq_n_s16(vaddq_s16(vaddq_s16(el, er), vbias), 1)));
    }
#endif
    for (; i < nh; ++i) {
        int32_t el = src[2U * i];
        int32_t er = (2U * i + 2U < n) ? src[2U * i + 2U] : el;
        d[i] = (int16_t)(src[2U * i + 1U] - ((el + er + (int32_t)(i & 1U)) >> 1));
    }

    s[0] = (int16_t)(src[0] + sym_div4((int32_t)d[0] + (int32_t)d[0]));
    uint32_t j = 1U;
#if defined(GPR_AN03_NEON)
    for (; j + 8U <= nh; j += 8U) {
        int16x8x2_t ev = vld2q_s16(src + 2U * j);
        int16x8_t dl = vld1q_s16(d + j - 1U);
        int16x8_t dr = vld1q_s16(d + j);
        vst1q_s16(s + j, vaddq_s16(ev.val[0], neon_sym_div4_s16(vaddq_s16(dl, dr))));
    }
#endif
    for (; j < nl; ++j) {
        int32_t dr = (j < nh) ? d[j] : d[nh - 1U];
        s[j] = (int16_t)(src[2U * j] + sym_div4((int32_t)d[j - 1U] + dr));
    }
}

static void dwt53_1d_inv_s16(int16_t *line, uint32_t n, int16_t *tmp) {
    if (n < 2U) return;
    const uint32_t nl = (n + 1U) >> 1;
    const uint32_t nh = n >> 1;
    const int16_t *s = line;
    const int16_t *d = line + nl;
    int16_t *e = tmp;

    e[0] = (int16_t)(s[0] - sym_div4((int32_t)d[0] + (int32_t)d[0]));
    uint32_t j = 1U;
#if defined(GPR_AN03_NEON)
    for (; j + 8U <= nh; j += 8U) {
        int16x8_t vs = vld1q_s16(s + j);
        int16x8_t dl = vld1q_s16(d + j - 1U);
        int16x8_t dr = vld1q_s16(d + j);
        vst1q_s16(e + j, vsubq_s16(vs, neon_sym_div4_s16(vaddq_s16(dl, dr))));
    }
#endif
    for (; j < nl; ++j) {
        int32_t dr = (j < nh) ? d[j] : d[nh - 1U];
        e[j] = (int16_t)(s[j] - sym_div4((int32_t)d[j - 1U] + dr));
    }

    uint32_t i = 0;
#if defined(GPR_AN03_NEON)
    const int16x8_t vbias = { 0, 1, 0, 1, 0, 1, 0, 1 };
    for (; i + 8U < nh; i += 8U) {
        int16x8_t el = vld1q_s16(e + i);
        int16x8_t er = vld1q_s16(e + i + 1U);
        int16x8_t vd = vld1q_s16(d + i);
        int16x8_t vo = vaddq_s16(vd, vshrq_n_s16(vaddq_s16(vaddq_s16(el, er), vbias), 1));
        int16x8x2_t paired = { { el, vo } };
        vst2q_s16(line + 2U * i, paired);
    }
#endif
    for (; i < nh; ++i) {
        int32_t el = e[i];
        int32_t er = (i + 1U < nl) ? e[i + 1U] : el;
        line[2U * i] = (int16_t)el;
        line[2U * i + 1U] = (int16_t)(d[i] + ((el + er + (int32_t)(i & 1U)) >> 1));
    }
    if (nl > nh) line[2U * nh] = e[nh];
}

/* Streaming L1-resident single-pass H0 + V0 5/3 lifting from immutable src_plane -> dst_plane.
 * Keeps only 5 rows (~19 KB @ 4K) in L1 cache, eliminating all Level-0 vertical DRAM thrashing. */
static void dwt53_lv0_stream_s16(const int16_t *src_plane, int16_t *dst_plane,
                                 uint32_t pw, uint32_t ph, int16_t *ring) {
    if (ph <= 1U) {
        dwt53_1d_fwd_to_s16(src_plane, pw, dst_plane);
        return;
    }
    int16_t *row_e0 = ring;
    int16_t *row_e1 = ring + (size_t)pw;
    int16_t *row_o  = ring + (size_t)pw * 2U;
    int16_t *d_prev = ring + (size_t)pw * 3U;
    int16_t *d_curr = ring + (size_t)pw * 4U;

    const uint32_t nl = (ph + 1U) >> 1;
    const uint32_t nh = ph >> 1;

    dwt53_1d_fwd_to_s16(src_plane, pw, row_e0);

    for (uint32_t i = 0; i < nh; ++i) {
        dwt53_1d_fwd_to_s16(src_plane + (size_t)(2U * i + 1U) * pw, pw, row_o);
        const int16_t *er_ptr = row_e0;
        if (i + 1U < nl) {
            dwt53_1d_fwd_to_s16(src_plane + (size_t)(2U * i + 2U) * pw, pw, row_e1);
            er_ptr = row_e1;
        }

        int16_t *dst_d = dst_plane + (size_t)(nl + i) * pw;
        int16_t *dst_s = dst_plane + (size_t)i * pw;
        const int32_t bias = (int32_t)(i & 1U);
        uint32_t x = 0;
#if defined(GPR_AN03_NEON)
        const int16x8_t vb = vdupq_n_s16((int16_t)bias);
        if (i > 0U) {
            for (; x + 8U <= pw; x += 8U) {
                int16x8_t ve0 = vld1q_s16(row_e0 + x);
                int16x8_t ver = vld1q_s16(er_ptr + x);
                int16x8_t vo  = vld1q_s16(row_o + x);
                int16x8_t vd  = vsubq_s16(vo, vshrq_n_s16(vaddq_s16(vaddq_s16(ve0, ver), vb), 1));
                vst1q_s16(d_curr + x, vd);
                vst1q_s16(dst_d + x, vd);
                int16x8_t vdl = vld1q_s16(d_prev + x);
                vst1q_s16(dst_s + x, vaddq_s16(ve0, neon_sym_div4_s16(vaddq_s16(vdl, vd))));
            }
        } else {
            for (; x + 8U <= pw; x += 8U) {
                int16x8_t ve0 = vld1q_s16(row_e0 + x);
                int16x8_t ver = vld1q_s16(er_ptr + x);
                int16x8_t vo  = vld1q_s16(row_o + x);
                int16x8_t vd  = vsubq_s16(vo, vshrq_n_s16(vaddq_s16(vaddq_s16(ve0, ver), vb), 1));
                vst1q_s16(d_curr + x, vd);
                vst1q_s16(dst_d + x, vd);
                vst1q_s16(dst_s + x, vaddq_s16(ve0, neon_sym_div4_s16(vaddq_s16(vd, vd))));
            }
        }
#endif
        for (; x < pw; ++x) {
            int16_t vd = (int16_t)(row_o[x] - (((int32_t)row_e0[x] + (int32_t)er_ptr[x] + bias) >> 1));
            d_curr[x] = vd;
            dst_d[x] = vd;
            int32_t dl = (i > 0U) ? d_prev[x] : vd;
            dst_s[x] = (int16_t)(row_e0[x] + sym_div4(dl + (int32_t)vd));
        }

        int16_t *sw = row_e0; row_e0 = row_e1; row_e1 = sw;
        sw = d_prev; d_prev = d_curr; d_curr = sw;
    }

    if (nl > nh) {
        int16_t *dst_s = dst_plane + (size_t)nh * pw;
        for (uint32_t x = 0; x < pw; ++x) {
            dst_s[x] = (int16_t)(row_e0[x] + sym_div4((int32_t)d_prev[x] + (int32_t)d_prev[x]));
        }
    }
}

static void dwt53_2d_fwd_s16(int16_t *plane, uint32_t stride, uint32_t pw, uint32_t ph,
                             unsigned levels, int16_t *vbuf, unsigned start_lv) {
    uint32_t cw = pw, ch = ph;
    for (unsigned lv = 0; lv < start_lv && lv < levels; ++lv) {
        cw = (cw + 1U) >> 1;
        ch = (ch + 1U) >> 1;
    }
    for (unsigned lv = start_lv; lv < levels; ++lv) {
        for (uint32_t y = 0; y < ch; ++y) {
            int16_t *row = plane + (size_t)y * stride;
            dwt53_1d_fwd_to_s16(row, cw, vbuf);
            memcpy(row, vbuf, (size_t)cw * sizeof(int16_t));
        }
        if (ch > 1U) {
            const uint32_t nl = (ch + 1U) >> 1;
            const uint32_t nh = ch >> 1;
            for (uint32_t x0 = 0; x0 < cw; x0 += AN03_VTILE_W) {
                const uint32_t tw = (x0 + AN03_VTILE_W <= cw) ? AN03_VTILE_W : (cw - x0);
                for (uint32_t i = 0; i < nh; ++i) {
                    const int16_t *r_odd = plane + (size_t)(2U * i + 1U) * stride + x0;
                    const int16_t *r_el  = plane + (size_t)(2U * i) * stride + x0;
                    const int16_t *r_er  = (i + 1U < nl) ? (plane + (size_t)(2U * i + 2U) * stride + x0) : r_el;
                    int16_t *dst_d = vbuf + (size_t)i * tw;
                    const int32_t bias = (int32_t)(i & 1U);
                    uint32_t x = 0;
#if defined(GPR_AN03_NEON)
                    const int16x8_t vb = vdupq_n_s16((int16_t)bias);
                    for (; x + 8U <= tw; x += 8U) {
                        int16x8_t vo = vld1q_s16(r_odd + x);
                        int16x8_t vl = vld1q_s16(r_el + x);
                        int16x8_t vr = vld1q_s16(r_er + x);
                        vst1q_s16(dst_d + x, vsubq_s16(vo, vshrq_n_s16(vaddq_s16(vaddq_s16(vl, vr), vb), 1)));
                    }
#endif
                    for (; x < tw; ++x)
                        dst_d[x] = (int16_t)(r_odd[x] - (((int32_t)r_el[x] + (int32_t)r_er[x] + bias) >> 1));
                }
                for (uint32_t i = 0; i < nl; ++i) {
                    const int16_t *r_even = plane + (size_t)(2U * i) * stride + x0;
                    const int16_t *r_dl = (i > 0U) ? (vbuf + (size_t)(i - 1U) * tw) : vbuf;
                    const int16_t *r_dr = (i < nh) ? (vbuf + (size_t)i * tw) : (vbuf + (size_t)(nh - 1U) * tw);
                    int16_t *dst_s = plane + (size_t)i * stride + x0;
                    uint32_t x = 0;
#if defined(GPR_AN03_NEON)
                    for (; x + 8U <= tw; x += 8U) {
                        int16x8_t ve = vld1q_s16(r_even + x);
                        int16x8_t vl = vld1q_s16(r_dl + x);
                        int16x8_t vr = vld1q_s16(r_dr + x);
                        vst1q_s16(dst_s + x, vaddq_s16(ve, neon_sym_div4_s16(vaddq_s16(vl, vr))));
                    }
#endif
                    for (; x < tw; ++x)
                        dst_s[x] = (int16_t)(r_even[x] + sym_div4((int32_t)r_dl[x] + (int32_t)r_dr[x]));
                }
                for (uint32_t i = 0; i < nh; ++i)
                    memcpy(plane + (size_t)(nl + i) * stride + x0, vbuf + (size_t)i * tw, (size_t)tw * sizeof(int16_t));
            }
        }
        cw = (cw + 1U) >> 1;
        ch = (ch + 1U) >> 1;
    }
}

static void dwt53_2d_inv_s16(int16_t *plane, uint32_t stride, uint32_t pw, uint32_t ph,
                             unsigned levels, int16_t *vbuf) {
    uint32_t ws[AN03_MAX_LEVELS + 1U], hs[AN03_MAX_LEVELS + 1U];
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
            for (uint32_t x0 = 0; x0 < cw; x0 += AN03_VTILE_W) {
                const uint32_t tw = (x0 + AN03_VTILE_W <= cw) ? AN03_VTILE_W : (cw - x0);
                int16_t *vbuf_e = vbuf;
                int16_t *vbuf_o = vbuf + (size_t)nl * tw;
                for (uint32_t i = 0; i < nl; ++i) {
                    const int16_t *r_s  = plane + (size_t)i * stride + x0;
                    const int16_t *r_dl = (i > 0U) ? (plane + (size_t)(nl + i - 1U) * stride + x0) : (plane + (size_t)nl * stride + x0);
                    const int16_t *r_dr = (i < nh) ? (plane + (size_t)(nl + i) * stride + x0) : (plane + (size_t)(nl + nh - 1U) * stride + x0);
                    int16_t *dst_e = vbuf_e + (size_t)i * tw;
                    uint32_t x = 0;
#if defined(GPR_AN03_NEON)
                    for (; x + 8U <= tw; x += 8U) {
                        int16x8_t vs = vld1q_s16(r_s + x);
                        int16x8_t vl = vld1q_s16(r_dl + x);
                        int16x8_t vr = vld1q_s16(r_dr + x);
                        vst1q_s16(dst_e + x, vsubq_s16(vs, neon_sym_div4_s16(vaddq_s16(vl, vr))));
                    }
#endif
                    for (; x < tw; ++x)
                        dst_e[x] = (int16_t)(r_s[x] - sym_div4((int32_t)r_dl[x] + (int32_t)r_dr[x]));
                }
                for (uint32_t i = 0; i < nh; ++i) {
                    const int16_t *r_d  = plane + (size_t)(nl + i) * stride + x0;
                    const int16_t *r_el = vbuf_e + (size_t)i * tw;
                    const int16_t *r_er = (i + 1U < nl) ? (vbuf_e + (size_t)(i + 1U) * tw) : r_el;
                    int16_t *dst_o = vbuf_o + (size_t)i * tw;
                    const int32_t bias = (int32_t)(i & 1U);
                    uint32_t x = 0;
#if defined(GPR_AN03_NEON)
                    const int16x8_t vb = vdupq_n_s16((int16_t)bias);
                    for (; x + 8U <= tw; x += 8U) {
                        int16x8_t vd = vld1q_s16(r_d + x);
                        int16x8_t vl = vld1q_s16(r_el + x);
                        int16x8_t vr = vld1q_s16(r_er + x);
                        vst1q_s16(dst_o + x, vaddq_s16(vd, vshrq_n_s16(vaddq_s16(vaddq_s16(vl, vr), vb), 1)));
                    }
#endif
                    for (; x < tw; ++x)
                        dst_o[x] = (int16_t)(r_d[x] + (((int32_t)r_el[x] + (int32_t)r_er[x] + bias) >> 1));
                }
                for (uint32_t i = 0; i < nh; ++i) {
                    memcpy(plane + (size_t)(2U * i) * stride + x0, vbuf_e + (size_t)i * tw, (size_t)tw * sizeof(int16_t));
                    memcpy(plane + (size_t)(2U * i + 1U) * stride + x0, vbuf_o + (size_t)i * tw, (size_t)tw * sizeof(int16_t));
                }
                if (nl > nh)
                    memcpy(plane + (size_t)(2U * nh) * stride + x0, vbuf_e + (size_t)nh * tw, (size_t)tw * sizeof(int16_t));
            }
        }
        for (uint32_t y = 0; y < ch; ++y)
            dwt53_1d_inv_s16(plane + (size_t)y * stride, cw, vbuf);
    }
}

/* ---- Exact int32 fallback for 14/16-bit HDR sensors ---- */

static void dwt53_1d_fwd_s32(int32_t *line, uint32_t n, int32_t *tmp) {
    if (n < 2U) return;
    const uint32_t nl = (n + 1U) >> 1, nh = n >> 1;
    int32_t *s = tmp, *d = tmp + nl;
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

static void dwt53_1d_inv_s32(int32_t *line, uint32_t n, int32_t *tmp) {
    if (n < 2U) return;
    const uint32_t nl = (n + 1U) >> 1, nh = n >> 1;
    const int32_t *s = line, *d = line + nl;
    int32_t *e = tmp;
    for (uint32_t i = 0; i < nl; ++i) {
        int32_t dr = (i < nh) ? d[i] : d[nh - 1U];
        int32_t dl = (i > 0U) ? d[i - 1U] : d[0];
        e[i] = s[i] - sym_div4(dl + dr);
    }
    for (uint32_t i = 0; i < nh; ++i) {
        int32_t el = e[i], er = (i + 1U < nl) ? e[i + 1U] : el;
        line[2U * i] = el;
        line[2U * i + 1U] = d[i] + ((el + er + (int32_t)(i & 1U)) >> 1);
    }
    if (nl > nh) line[2U * nh] = e[nh];
}

static void dwt53_2d_fwd_s32(int32_t *plane, uint32_t stride, uint32_t pw, uint32_t ph,
                             unsigned levels, int32_t *vbuf) {
    uint32_t cw = pw, ch = ph;
    for (unsigned lv = 0; lv < levels; ++lv) {
        for (uint32_t y = 0; y < ch; ++y) dwt53_1d_fwd_s32(plane + (size_t)y * stride, cw, vbuf);
        if (ch > 1U) {
            const uint32_t nl = (ch + 1U) >> 1, nh = ch >> 1;
            for (uint32_t i = 0; i < nh; ++i) {
                const int32_t *ro = plane + (size_t)(2U * i + 1U) * stride;
                const int32_t *rl = plane + (size_t)(2U * i) * stride;
                const int32_t *rr = (i + 1U < nl) ? (plane + (size_t)(2U * i + 2U) * stride) : rl;
                int32_t *dd = vbuf + (size_t)i * cw;
                int32_t bias = (int32_t)(i & 1U);
                for (uint32_t x = 0; x < cw; ++x) dd[x] = ro[x] - ((rl[x] + rr[x] + bias) >> 1);
            }
            for (uint32_t i = 0; i < nl; ++i) {
                const int32_t *re = plane + (size_t)(2U * i) * stride;
                const int32_t *dl = (i > 0U) ? (vbuf + (size_t)(i - 1U) * cw) : vbuf;
                const int32_t *dr = (i < nh) ? (vbuf + (size_t)i * cw) : (vbuf + (size_t)(nh - 1U) * cw);
                int32_t *ds = plane + (size_t)i * stride;
                for (uint32_t x = 0; x < cw; ++x) ds[x] = re[x] + sym_div4(dl[x] + dr[x]);
            }
            for (uint32_t i = 0; i < nh; ++i)
                memcpy(plane + (size_t)(nl + i) * stride, vbuf + (size_t)i * cw, (size_t)cw * sizeof(int32_t));
        }
        cw = (cw + 1U) >> 1; ch = (ch + 1U) >> 1;
    }
}

static void dwt53_2d_inv_s32(int32_t *plane, uint32_t stride, uint32_t pw, uint32_t ph,
                             unsigned levels, int32_t *vbuf) {
    uint32_t ws[AN03_MAX_LEVELS + 1U], hs[AN03_MAX_LEVELS + 1U];
    ws[0] = pw; hs[0] = ph;
    for (unsigned lv = 0; lv < levels; ++lv) {
        ws[lv + 1U] = (ws[lv] + 1U) >> 1;
        hs[lv + 1U] = (hs[lv] + 1U) >> 1;
    }
    for (int lv = (int)levels - 1; lv >= 0; --lv) {
        uint32_t cw = ws[lv], ch = hs[lv];
        if (ch > 1U) {
            const uint32_t nl = (ch + 1U) >> 1, nh = ch >> 1;
            int32_t *ve = vbuf, *vo = vbuf + (size_t)nl * cw;
            for (uint32_t i = 0; i < nl; ++i) {
                const int32_t *rs = plane + (size_t)i * stride;
                const int32_t *dl = (i > 0U) ? (plane + (size_t)(nl + i - 1U) * stride) : (plane + (size_t)nl * stride);
                const int32_t *dr = (i < nh) ? (plane + (size_t)(nl + i) * stride) : (plane + (size_t)(nl + nh - 1U) * stride);
                int32_t *de = ve + (size_t)i * cw;
                for (uint32_t x = 0; x < cw; ++x) de[x] = rs[x] - sym_div4(dl[x] + dr[x]);
            }
            for (uint32_t i = 0; i < nh; ++i) {
                const int32_t *rd = plane + (size_t)(nl + i) * stride;
                const int32_t *el = ve + (size_t)i * cw;
                const int32_t *er = (i + 1U < nl) ? (ve + (size_t)(i + 1U) * cw) : el;
                int32_t *doo = vo + (size_t)i * cw;
                int32_t bias = (int32_t)(i & 1U);
                for (uint32_t x = 0; x < cw; ++x) doo[x] = rd[x] + ((el[x] + er[x] + bias) >> 1);
            }
            for (uint32_t i = 0; i < nh; ++i) {
                memcpy(plane + (size_t)(2U * i) * stride, ve + (size_t)i * cw, (size_t)cw * sizeof(int32_t));
                memcpy(plane + (size_t)(2U * i + 1U) * stride, vo + (size_t)i * cw, (size_t)cw * sizeof(int32_t));
            }
            if (nl > nh) memcpy(plane + (size_t)(2U * nh) * stride, ve + (size_t)nh * cw, (size_t)cw * sizeof(int32_t));
        }
        for (uint32_t y = 0; y < ch; ++y) dwt53_1d_inv_s32(plane + (size_t)y * stride, cw, vbuf);
    }
}

/* ---- Plane-Calibrated Subband Quantization (GS, GD, RG_site, BG_site) ---- */

typedef struct {
    int32_t  ll_step;
    int32_t  thresh[AN03_MAX_LEVELS][3];
    int32_t  step[AN03_MAX_LEVELS][3];
    double   eta_removed_var;
    uint32_t drop_lv0;
} an03_quant_table;

/* Plane index: 0=GS (std 1/sqrt(2)), 1=GD (std sqrt(2)), 2=RG_site (std sqrt(1.25)), 3=BG_site (std sqrt(1.25)) */
static void build_plane_quant_table(float step_sigma, unsigned levels, unsigned plane_id,
                                    uint32_t caq_mode, an03_quant_table *qt) {
    static const double kPlaneNoiseStd[4] = {
        0.7071067811865475, /* GS: mean of 2 independent greens -> sigma / sqrt(2) */
        1.4142135623730951, /* GD: diff of 2 independent greens -> sigma * sqrt(2) */
        1.2298373876248843, /* RG_site: sqrt(1.25) * 1.10 gentle chroma weighting  */
        1.2298373876248843  /* BG_site: sqrt(1.25) * 1.10 gentle chroma weighting  */
    };
    const unsigned pid = plane_id & 3U;
    const double p_scale = kPlaneNoiseStd[pid];
    const double s_sigma = (double)step_sigma * p_scale;
    int32_t lls = (int32_t)llround(2.0 * s_sigma);
    qt->ll_step = (lls < 1) ? 1 : lls;
    qt->drop_lv0 = (caq_mode == GPR_AN03_CAQ_HIGH && pid >= 2U && levels >= 2U) ? 1U : 0U;

    static const double kThreshMult[AN03_MAX_LEVELS] = { 2.50, 1.15, 0.50 };
    static const double kStepMult[AN03_MAX_LEVELS]   = { 1.85, 0.95, 0.50 };
    static const double kAreaWeight[AN03_MAX_LEVELS] = { 0.75, 0.1875, 0.046875 };

    double ll_norm2 = 1.0;
    double eta_sum = 0.0;
    for (unsigned lv = 0; lv < levels; ++lv) {
        double caq_mult = 1.0;
        if (pid >= 1U) {
            if (caq_mode == GPR_AN03_CAQ_MEDIUM) {
                if (lv == 0U) caq_mult = (pid == 1U) ? 1.40 : 1.75;
                else if (lv == 1U) caq_mult = (pid == 1U) ? 1.15 : 1.30;
            } else if (caq_mode == GPR_AN03_CAQ_HIGH) {
                if (pid == 1U) {
                    if (lv == 0U) caq_mult = 1.85;
                    else if (lv == 1U) caq_mult = 1.35;
                } else {
                    if (lv == 1U) caq_mult = 1.40;
                    else if (lv == 2U) caq_mult = 1.15;
                }
            }
        }
        double sig_hl_lh = AN03_FP_SCALE * ll_norm2 * 1.03832798286476;
        double sig_hh    = AN03_FP_SCALE * ll_norm2 * 1.50000000000000;
        double sigs[3]   = { sig_hl_lh, sig_hl_lh, sig_hh };
        for (int b = 0; b < 3; ++b) {
            int32_t th = (int32_t)llround(kThreshMult[lv] * caq_mult * s_sigma * sigs[b]);
            int32_t st = (int32_t)llround(kStepMult[lv]   * caq_mult * s_sigma * sigs[b]);
            qt->thresh[lv][b] = (th < 1) ? 1 : th;
            qt->step[lv][b]   = (st < 1) ? 1 : st;
        }
        double tau = kThreshMult[lv] * (double)step_sigma;
        double nu = erf(tau * 0.7071067811865475) - 0.7978845608028654 * tau * exp(-0.5 * tau * tau);
        if (nu > 0.0) eta_sum += kAreaWeight[lv] * (nu > 1.0 ? 1.0 : nu);
        ll_norm2 *= 0.71875;
    }
    qt->eta_removed_var = eta_sum;
}

/* ---- HTJ2K-Style 2x2 Quad Band Entropy Coder (E1-style) ---- */

static void encode_ll_s16(an03_writer *bw, int16_t *plane, uint32_t stride,
                          uint32_t ll_w, uint32_t ll_h, int32_t ll_step) {
    const int32_t half = ll_step >> 1;
    uint32_t acc = 8U, cnt = 2U;
    for (uint32_t y = 0; y < ll_h; ++y) {
        int16_t *row = plane + (size_t)y * stride;
        const int16_t *prev = (y > 0U) ? (plane + (size_t)(y - 1U) * stride) : NULL;
        for (uint32_t x = 0; x < ll_w; ++x) {
            int32_t w = row[x];
            int32_t q = (ll_step <= 1) ? w : ((w >= 0) ? ((w + half) / ll_step) : -((-w + half) / ll_step));
            row[x] = (int16_t)q;
            int32_t pred = (y == 0U && x == 0U) ? 0 : (y == 0U) ? row[x - 1U] : (x == 0U) ? prev[0] : med_predict(row[x - 1U], prev[x], prev[x - 1U]);
            uint32_t u = zigzag_encode(q - pred);
            bw_put_gr(bw, u, rice_k(acc, cnt));
            acc += u; cnt++;
            if (cnt >= 64U) { acc = (acc + 1U) >> 1; cnt >>= 1; }
        }
    }
}

static int decode_ll_s16(an03_reader *br, int16_t *plane, uint32_t stride,
                         uint32_t ll_w, uint32_t ll_h, int32_t ll_step) {
    uint32_t acc = 8U, cnt = 2U;
    for (uint32_t y = 0; y < ll_h; ++y) {
        int16_t *row = plane + (size_t)y * stride;
        const int16_t *prev = (y > 0U) ? (plane + (size_t)(y - 1U) * stride) : NULL;
        for (uint32_t x = 0; x < ll_w; ++x) {
            int32_t pred = (y == 0U && x == 0U) ? 0 : (y == 0U) ? row[x - 1U] : (x == 0U) ? prev[0] : med_predict(row[x - 1U], prev[x], prev[x - 1U]);
            uint32_t u = br_get_gr(br, rice_k(acc, cnt));
            if (br->corrupt) return GPR_AN_CORRUPT;
            int32_t q = pred + zigzag_decode(u);
            if (q < -32768 || q > 32767) return GPR_AN_CORRUPT;
            row[x] = (int16_t)q;
            acc += u; cnt++;
            if (cnt >= 64U) { acc = (acc + 1U) >> 1; cnt >>= 1; }
        }
    }
    if (ll_step > 1) {
        for (uint32_t y = 0; y < ll_h; ++y) {
            int16_t *row = plane + (size_t)y * stride;
            for (uint32_t x = 0; x < ll_w; ++x) {
                int32_t v = (int32_t)row[x] * ll_step;
                if (v < -32768 || v > 32767) return GPR_AN_CORRUPT;
                row[x] = (int16_t)v;
            }
        }
    }
    return GPR_AN_OK;
}

static void encode_detail_quad_s16(an03_writer *bw, const int16_t *plane, uint32_t stride,
                                   uint32_t x0, uint32_t y0, uint32_t bw_w, uint32_t bh_h,
                                   int32_t thresh, int32_t step) {
    if (bw_w == 0U || bh_h == 0U) return;
    const uint32_t qw = (bw_w + 1U) >> 1;
    const uint32_t qh = (bh_h + 1U) >> 1;
    uint32_t run_acc = 12U, run_cnt = 2U;
    uint32_t val_acc = 4U,  val_cnt = 2U;
    uint32_t qrun = 0U;
    const uint32_t ustep = (uint32_t)step;
    const uint64_t inv_step = (ustep > 1U) ? ((1ULL << 32) + (uint64_t)ustep - 1ULL) / (uint64_t)ustep : 0ULL;
#if defined(GPR_AN03_NEON)
    const int16x8_t vthresh = vdupq_n_s16((int16_t)(thresh > 32767 ? 32767 : thresh));
#endif

    for (uint32_t qy = 0; qy < qh; ++qy) {
        const uint32_t y = 2U * qy;
        const int has_y1 = (y + 1U < bh_h);
        const int16_t *r0 = plane + (size_t)(y0 + y) * stride + x0;
        const int16_t *r1 = has_y1 ? (r0 + stride) : NULL;
        uint32_t qx = 0U;
        while (qx < qw) {
#if defined(GPR_AN03_NEON)
            /* Check 4 quads (8 coeffs x 2 rows = 16 coeffs) in one NEON pass! */
            if (has_y1) {
                while ((qx + 4U) * 2U <= bw_w) {
                    uint32_t x = 2U * qx;
                    int16x8_t a0 = vabsq_s16(vld1q_s16(r0 + x));
                    int16x8_t a1 = vabsq_s16(vld1q_s16(r1 + x));
                    uint16x8_t m = vorrq_u16(vcgeq_s16(a0, vthresh), vcgeq_s16(a1, vthresh));
                    if (vmaxvq_u16(m) == 0U) {
                        qrun += 4U;
                        qx += 4U;
                    } else {
                        break;
                    }
                }
                if (qx >= qw) break;
            }
#endif
            const uint32_t x = 2U * qx;
            const int has_x1 = (x + 1U < bw_w);
            int32_t v[4] = {
                r0[x],
                has_x1 ? r0[x + 1U] : 0,
                has_y1 ? r1[x] : 0,
                (has_y1 && has_x1) ? r1[x + 1U] : 0
            };
            int32_t av[4] = {
                v[0] >= 0 ? v[0] : -v[0],
                v[1] >= 0 ? v[1] : -v[1],
                v[2] >= 0 ? v[2] : -v[2],
                v[3] >= 0 ? v[3] : -v[3]
            };
            uint32_t mask = ((av[0] >= thresh) ? 1U : 0U) |
                            ((av[1] >= thresh) ? 2U : 0U) |
                            ((av[2] >= thresh) ? 4U : 0U) |
                            ((av[3] >= thresh) ? 8U : 0U);
            qx++;
            if (mask == 0U) {
                qrun++;
            } else {
                bw_put_gr(bw, qrun, rice_k(run_acc, run_cnt));
                run_acc += qrun; run_cnt++;
                if (run_cnt >= 64U) { run_acc = (run_acc + 1U) >> 1; run_cnt >>= 1; }
                qrun = 0U;

                bw_put(bw, mask - 1U, 4U); /* 4-bit significance mask (values 0..14 represent 1..15) */
                for (unsigned k = 0; k < 4U; ++k) {
                    if (mask & (1U << k)) {
                        uint32_t diff = (uint32_t)(av[k] - thresh);
                        uint32_t mag_m1 = (ustep > 1U) ? (uint32_t)(((uint64_t)diff * inv_step) >> 32) : diff;
                        uint32_t u = (v[k] >= 0) ? (mag_m1 << 1) : ((mag_m1 << 1) | 1U);
                        bw_put_gr(bw, u, rice_k(val_acc, val_cnt));
                        val_acc += u; val_cnt++;
                        if (val_cnt >= 64U) { val_acc = (val_acc + 1U) >> 1; val_cnt >>= 1; }
                    }
                }
            }
        }
    }
    if (qrun > 0U) {
        bw_put_gr(bw, qrun, rice_k(run_acc, run_cnt));
    }
}

static int decode_detail_quad_s16(an03_reader *br, int16_t *plane, uint32_t stride,
                                  uint32_t x0, uint32_t y0, uint32_t bw_w, uint32_t bh_h,
                                  int32_t thresh, int32_t step) {
    const uint32_t qw = (bw_w + 1U) >> 1;
    const uint32_t qh = (bh_h + 1U) >> 1;
    const uint64_t total_q = (uint64_t)qw * (uint64_t)qh;
    if (total_q == 0ULL) return GPR_AN_OK;
    const int32_t bias = (step * 3) >> 3;
    uint32_t run_acc = 12U, run_cnt = 2U;
    uint32_t val_acc = 4U,  val_cnt = 2U;
    uint64_t qidx = 0ULL;
    uint32_t qy = 0U, qx = 0U;

    while (qidx < total_q) {
        uint32_t qrun = br_get_gr(br, rice_k(run_acc, run_cnt));
        if (br->corrupt || (uint64_t)qrun > total_q - qidx) return GPR_AN_CORRUPT;
        qidx += (uint64_t)qrun;
        run_acc += qrun; run_cnt++;
        if (run_cnt >= 64U) { run_acc = (run_acc + 1U) >> 1; run_cnt >>= 1; }

        if (qidx < total_q) {
            uint64_t adv = (uint64_t)qx + (uint64_t)qrun;
            if (adv < (uint64_t)qw) {
                qx = (uint32_t)adv;
            } else {
                qy += (uint32_t)(adv / qw);
                qx = (uint32_t)(adv % qw);
            }
            uint32_t m_raw = br_get(br, 4U);
            if (br->corrupt || m_raw > 14U) return GPR_AN_CORRUPT;
            uint32_t mask = m_raw + 1U;
            const uint32_t y = 2U * qy;
            const uint32_t x = 2U * qx;
            for (unsigned k = 0; k < 4U; ++k) {
                if (mask & (1U << k)) {
                    uint32_t dy = k >> 1, dx = k & 1U;
                    if (y + dy >= bh_h || x + dx >= bw_w) return GPR_AN_CORRUPT;
                    uint32_t u = br_get_gr(br, rice_k(val_acc, val_cnt));
                    if (br->corrupt || u > (1U << 22)) return GPR_AN_CORRUPT;
                    val_acc += u; val_cnt++;
                    if (val_cnt >= 64U) { val_acc = (val_acc + 1U) >> 1; val_cnt >>= 1; }
                    int32_t aw_hat = thresh + (int32_t)(u >> 1) * step + bias;
                    int32_t w_hat = (u & 1U) ? -aw_hat : aw_hat;
                    if (w_hat < -32768 || w_hat > 32767) return GPR_AN_CORRUPT;
                    plane[(size_t)(y0 + y + dy) * stride + (x0 + x + dx)] = (int16_t)w_hat;
                }
            }
            qidx++;
            if (++qx == qw) { qx = 0U; qy++; }
        }
    }
    return GPR_AN_OK;
}

static void encode_ll_s32(an03_writer *bw, int32_t *plane, uint32_t stride,
                          uint32_t ll_w, uint32_t ll_h, int32_t ll_step) {
    const int32_t half = ll_step >> 1;
    uint32_t acc = 8U, cnt = 2U;
    for (uint32_t y = 0; y < ll_h; ++y) {
        int32_t *row = plane + (size_t)y * stride;
        const int32_t *prev = (y > 0U) ? (plane + (size_t)(y - 1U) * stride) : NULL;
        for (uint32_t x = 0; x < ll_w; ++x) {
            int32_t w = row[x];
            int32_t q = (ll_step <= 1) ? w : ((w >= 0) ? ((w + half) / ll_step) : -((-w + half) / ll_step));
            row[x] = q;
            int32_t pred = (y == 0U && x == 0U) ? 0 : (y == 0U) ? row[x - 1U] : (x == 0U) ? prev[0] : med_predict(row[x - 1U], prev[x], prev[x - 1U]);
            uint32_t u = zigzag_encode(q - pred);
            bw_put_gr(bw, u, rice_k(acc, cnt));
            acc += u; cnt++;
            if (cnt >= 64U) { acc = (acc + 1U) >> 1; cnt >>= 1; }
        }
    }
}

static int decode_ll_s32(an03_reader *br, int32_t *plane, uint32_t stride,
                         uint32_t ll_w, uint32_t ll_h, int32_t ll_step) {
    uint32_t acc = 8U, cnt = 2U;
    for (uint32_t y = 0; y < ll_h; ++y) {
        int32_t *row = plane + (size_t)y * stride;
        const int32_t *prev = (y > 0U) ? (plane + (size_t)(y - 1U) * stride) : NULL;
        for (uint32_t x = 0; x < ll_w; ++x) {
            int32_t pred = (y == 0U && x == 0U) ? 0 : (y == 0U) ? row[x - 1U] : (x == 0U) ? prev[0] : med_predict(row[x - 1U], prev[x], prev[x - 1U]);
            uint32_t u = br_get_gr(br, rice_k(acc, cnt));
            if (br->corrupt) return GPR_AN_CORRUPT;
            int32_t q = pred + zigzag_decode(u);
            if (q < -1048576 || q > 1048576) return GPR_AN_CORRUPT;
            row[x] = q;
            acc += u; cnt++;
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

static void encode_detail_quad_s32(an03_writer *bw, const int32_t *plane, uint32_t stride,
                                   uint32_t x0, uint32_t y0, uint32_t bw_w, uint32_t bh_h,
                                   int32_t thresh, int32_t step) {
    if (bw_w == 0U || bh_h == 0U) return;
    const uint32_t qw = (bw_w + 1U) >> 1, qh = (bh_h + 1U) >> 1;
    uint32_t run_acc = 12U, run_cnt = 2U, val_acc = 4U, val_cnt = 2U, qrun = 0U;
    for (uint32_t qy = 0; qy < qh; ++qy) {
        const uint32_t y = 2U * qy;
        const int has_y1 = (y + 1U < bh_h);
        const int32_t *r0 = plane + (size_t)(y0 + y) * stride + x0;
        const int32_t *r1 = has_y1 ? (r0 + stride) : NULL;
        for (uint32_t qx = 0; qx < qw; ++qx) {
            const uint32_t x = 2U * qx;
            const int has_x1 = (x + 1U < bw_w);
            int32_t v[4] = { r0[x], has_x1 ? r0[x + 1U] : 0, has_y1 ? r1[x] : 0, (has_y1 && has_x1) ? r1[x + 1U] : 0 };
            int32_t av[4] = { v[0]>=0?v[0]:-v[0], v[1]>=0?v[1]:-v[1], v[2]>=0?v[2]:-v[2], v[3]>=0?v[3]:-v[3] };
            uint32_t mask = ((av[0]>=thresh)?1U:0U)|((av[1]>=thresh)?2U:0U)|((av[2]>=thresh)?4U:0U)|((av[3]>=thresh)?8U:0U);
            if (mask == 0U) {
                qrun++;
            } else {
                bw_put_gr(bw, qrun, rice_k(run_acc, run_cnt));
                run_acc += qrun; run_cnt++;
                if (run_cnt >= 64U) { run_acc = (run_acc + 1U) >> 1; run_cnt >>= 1; }
                qrun = 0U;
                bw_put(bw, mask - 1U, 4U);
                for (unsigned k = 0; k < 4U; ++k) {
                    if (mask & (1U << k)) {
                        uint32_t mag_m1 = (uint32_t)((av[k] - thresh) / step);
                        uint32_t u = (v[k] >= 0) ? (mag_m1 << 1) : ((mag_m1 << 1) | 1U);
                        bw_put_gr(bw, u, rice_k(val_acc, val_cnt));
                        val_acc += u; val_cnt++;
                        if (val_cnt >= 64U) { val_acc = (val_acc + 1U) >> 1; val_cnt >>= 1; }
                    }
                }
            }
        }
    }
    if (qrun > 0U) bw_put_gr(bw, qrun, rice_k(run_acc, run_cnt));
}

static int decode_detail_quad_s32(an03_reader *br, int32_t *plane, uint32_t stride,
                                  uint32_t x0, uint32_t y0, uint32_t bw_w, uint32_t bh_h,
                                  int32_t thresh, int32_t step) {
    const uint32_t qw = (bw_w + 1U) >> 1, qh = (bh_h + 1U) >> 1;
    const uint64_t total_q = (uint64_t)qw * (uint64_t)qh;
    if (total_q == 0ULL) return GPR_AN_OK;
    const int32_t bias = (step * 3) >> 3;
    uint32_t run_acc = 12U, run_cnt = 2U, val_acc = 4U, val_cnt = 2U;
    uint64_t qidx = 0ULL;
    uint32_t qy = 0U, qx = 0U;
    while (qidx < total_q) {
        uint32_t qrun = br_get_gr(br, rice_k(run_acc, run_cnt));
        if (br->corrupt || (uint64_t)qrun > total_q - qidx) return GPR_AN_CORRUPT;
        qidx += (uint64_t)qrun;
        run_acc += qrun; run_cnt++;
        if (run_cnt >= 64U) { run_acc = (run_acc + 1U) >> 1; run_cnt >>= 1; }
        if (qidx < total_q) {
            uint64_t adv = (uint64_t)qx + (uint64_t)qrun;
            if (adv < (uint64_t)qw) qx = (uint32_t)adv;
            else { qy += (uint32_t)(adv / qw); qx = (uint32_t)(adv % qw); }
            uint32_t m_raw = br_get(br, 4U);
            if (br->corrupt || m_raw > 14U) return GPR_AN_CORRUPT;
            uint32_t mask = m_raw + 1U;
            const uint32_t y = 2U * qy, x = 2U * qx;
            for (unsigned k = 0; k < 4U; ++k) {
                if (mask & (1U << k)) {
                    uint32_t dy = k >> 1, dx = k & 1U;
                    if (y + dy >= bh_h || x + dx >= bw_w) return GPR_AN_CORRUPT;
                    uint32_t u = br_get_gr(br, rice_k(val_acc, val_cnt));
                    if (br->corrupt || u > (1U << 22)) return GPR_AN_CORRUPT;
                    val_acc += u; val_cnt++;
                    if (val_cnt >= 64U) { val_acc = (val_acc + 1U) >> 1; val_cnt >>= 1; }
                    int32_t aw_hat = thresh + (int32_t)(u >> 1) * step + bias;
                    plane[(size_t)(y0 + y + dy) * stride + (x0 + x + dx)] = (u & 1U) ? -aw_hat : aw_hat;
                }
            }
            qidx++;
            if (++qx == qw) { qx = 0U; qy++; }
        }
    }
    return GPR_AN_OK;
}

/* ---- Reversible Site-Aligned 4:4:4 Star-Tetrix Green-Average Subtraction ---- */
/* cfa_phase: 0=RGGB, 1=GBRG, 2=GRBG, 3=BGGR
 * For diag_green=0 (RGGB/BGGR): G1=(0,1), G2=(1,0), C0=(0,0), C1=(1,1)
 *   C0 at (2y,2x) is surrounded by: right=G1(y,x), left=G1(y,x-1), down=G2(y,x), up=G2(y-1,x)
 *   C1 at (2y+1,2x+1) is surrounded by: left=G2(y,x), right=G2(y,x+1), up=G1(y,x), down=G1(y+1,x)
 * For diag_green=1 (GBRG/GRBG): G1=(0,0), G2=(1,1), C0=(0,1), C1=(1,0)
 *   C0 at (2y,2x+1) is surrounded by: left=G1(y,x), right=G1(y,x+1), down=G2(y,x), up=G2(y-1,x)
 *   C1 at (2y+1,2x) is surrounded by: right=G2(y,x), left=G2(y,x-1), up=G1(y,x), down=G1(y+1,x)
 */

typedef struct {
    const uint16_t *src;
    uint32_t width, pw, ph, mask, cfa_phase;
    const int32_t *flut;
    int32_t z_off;
    int16_t *p_gs, *p_gd, *p_c0, *p_c1;
    uint32_t y_start, y_end;
} an03_st_slice;

static void *star_tetrix_slice_s16(void *arg) {
    an03_st_slice *s = (an03_st_slice *)arg;
    const uint32_t width = s->width, pw = s->pw, ph = s->ph, mask = s->mask;
    const int diag_g = (s->cfa_phase == 1U || s->cfa_phase == 2U);
    const int32_t *flut = s->flut;
    const int32_t z_off = s->z_off;

    /* Single-pass per-row fused Anscombe LUT + 4-neighbor site-aligned green subtraction + Haar!
     * Uses 3 tiny stack/heap rows for g1_cur, g2_cur, g2_up, g1_dn -> zero extra DRAM passes! */
    const uint32_t y0 = s->y_start, y1 = s->y_end;
    if (y0 >= y1) return NULL;
    int16_t *buf = (int16_t *)malloc((size_t)pw * 4U * sizeof(int16_t));
    if (!buf) return NULL;
    int16_t *g1_cur = buf;
    int16_t *g1_nxt = buf + pw;
    int16_t *g2_prv = buf + (size_t)pw * 2U;
    int16_t *g2_cur = buf + (size_t)pw * 3U;

    /* Preload g2_prv (row y0-1 if y0>0 else row y0) and g1_cur (row y0) */
    {
        uint32_t y_up = (y0 > 0U) ? (y0 - 1U) : 0U;
        const uint16_t *r0u = s->src + (size_t)(2U * y_up) * width;
        const uint16_t *r1u = r0u + width;
        if (!diag_g) {
            for (uint32_t x = 0; x < pw; ++x) g2_prv[x] = (int16_t)(flut[r1u[2U * x] & mask] - z_off);
        } else {
            for (uint32_t x = 0; x < pw; ++x) g2_prv[x] = (int16_t)(flut[r1u[2U * x + 1U] & mask] - z_off);
        }
        const uint16_t *r0 = s->src + (size_t)(2U * y0) * width;
        if (!diag_g) {
            for (uint32_t x = 0; x < pw; ++x) g1_cur[x] = (int16_t)(flut[r0[2U * x + 1U] & mask] - z_off);
        } else {
            for (uint32_t x = 0; x < pw; ++x) g1_cur[x] = (int16_t)(flut[r0[2U * x] & mask] - z_off);
        }
    }

    for (uint32_t y = y0; y < y1; ++y) {
        const uint16_t *r0 = s->src + (size_t)(2U * y) * width;
        const uint16_t *r1 = r0 + width;
        int16_t *o_gs = s->p_gs + (size_t)y * pw;
        int16_t *o_gd = s->p_gd + (size_t)y * pw;
        int16_t *o_c0 = s->p_c0 + (size_t)y * pw;
        int16_t *o_c1 = s->p_c1 + (size_t)y * pw;

        /* Load g2_cur for row y and g1_nxt for row y+1 (clamped to ph-1) */
        const uint16_t *r0_dn = (y + 1U < ph) ? (s->src + (size_t)(2U * (y + 1U)) * width) : r0;
        if (!diag_g) {
            for (uint32_t x = 0; x < pw; ++x) {
                g2_cur[x] = (int16_t)(flut[r1[2U * x] & mask] - z_off);
                g1_nxt[x] = (y + 1U < ph) ? (int16_t)(flut[r0_dn[2U * x + 1U] & mask] - z_off) : g1_cur[x];
                o_c0[x]   = (int16_t)(flut[r0[2U * x] & mask] - z_off);
                o_c1[x]   = (int16_t)(flut[r1[2U * x + 1U] & mask] - z_off);
            }
        } else {
            for (uint32_t x = 0; x < pw; ++x) {
                g2_cur[x] = (int16_t)(flut[r1[2U * x + 1U] & mask] - z_off);
                g1_nxt[x] = (y + 1U < ph) ? (int16_t)(flut[r0_dn[2U * x] & mask] - z_off) : g1_cur[x];
                o_c0[x]   = (int16_t)(flut[r0[2U * x + 1U] & mask] - z_off);
                o_c1[x]   = (int16_t)(flut[r1[2U * x] & mask] - z_off);
            }
        }

        const int16_t *g2_up = (y > 0U) ? g2_prv : g2_cur;
        /* Fused site-aligned green subtraction + Haar (GS, GD) in L1! */
        for (uint32_t x = 0; x < pw; ++x) {
            uint32_t xm = (x > 0U) ? (x - 1U) : 0U;
            uint32_t xp = (x + 1U < pw) ? (x + 1U) : (pw - 1U);
            int32_t g1v = g1_cur[x], g2v = g2_cur[x];
            int32_t gc0 = !diag_g ? ((g1v + g1_cur[xm] + g2v + g2_up[x] + 2) >> 2)
                                  : ((g1v + g1_cur[xp] + g2v + g2_up[x] + 2) >> 2);
            int32_t gc1 = !diag_g ? ((g2v + g2_cur[xp] + g1v + g1_nxt[x] + 2) >> 2)
                                  : ((g2v + g2_cur[xm] + g1v + g1_nxt[x] + 2) >> 2);
            o_c0[x] = (int16_t)(o_c0[x] - gc0);
            o_c1[x] = (int16_t)(o_c1[x] - gc1);
            int32_t gd = g1v - g2v;
            o_gs[x] = (int16_t)(g2v + (gd >> 1));
            o_gd[x] = (int16_t)gd;
        }

        int16_t *sw = g1_cur; g1_cur = g1_nxt; g1_nxt = sw;
        sw = g2_prv; g2_prv = g2_cur; g2_cur = sw;
    }
    free(buf);
    return NULL;
}

static void star_tetrix_fwd_s16(const uint16_t *src, uint32_t width, uint32_t pw, uint32_t ph,
                                uint32_t mask, uint32_t cfa_phase, const int32_t *flut, int32_t z_off,
                                int16_t *p_gs, int16_t *p_gd, int16_t *p_c0, int16_t *p_c1,
                                int single_thread) {
    an03_st_slice sl[4];
    for (unsigned i = 0; i < 4U; ++i) {
        sl[i].src = src; sl[i].width = width; sl[i].pw = pw; sl[i].ph = ph;
        sl[i].mask = mask; sl[i].cfa_phase = cfa_phase; sl[i].flut = flut; sl[i].z_off = z_off;
        sl[i].p_gs = p_gs; sl[i].p_gd = p_gd; sl[i].p_c0 = p_c0; sl[i].p_c1 = p_c1;
        sl[i].y_start = (ph * i) / 4U;
        sl[i].y_end   = (ph * (i + 1U)) / 4U;
    }
#if defined(GPR_AN03_PTHREADS)
    if (!single_thread && (uint64_t)pw * (uint64_t)ph >= 16384ULL) {
        pthread_t th[3];
        unsigned sp = 0;
        for (unsigned i = 0; i < 3U; ++i) {
            if (pthread_create(&th[i], NULL, star_tetrix_slice_s16, &sl[i + 1U]) == 0) sp |= (1U << i);
            else star_tetrix_slice_s16(&sl[i + 1U]);
        }
        star_tetrix_slice_s16(&sl[0]);
        for (unsigned i = 0; i < 3U; ++i) if (sp & (1U << i)) pthread_join(th[i], NULL);
        return;
    }
#endif
    for (unsigned i = 0; i < 4U; ++i) star_tetrix_slice_s16(&sl[i]);
}

static void star_tetrix_inv_s16(int16_t *p_gs, int16_t *p_gd, const int16_t *p_c0, const int16_t *p_c1,
                                uint32_t width, uint32_t pw, uint32_t ph, uint32_t cfa_phase,
                                const uint16_t *ilut, int32_t lmin, int32_t lmax, int32_t z_off,
                                uint16_t *dst) {
    const int diag_g = (cfa_phase == 1U || cfa_phase == 2U);
    /* Pass 1: Inverse Haar (GS, GD) -> (G1 in p_gs, G2 in p_gd) */
    const size_t n = (size_t)pw * ph;
    size_t i = 0;
#if defined(GPR_AN03_NEON)
    for (; i + 8U <= n; i += 8U) {
        int16x8_t vgs = vld1q_s16(p_gs + i);
        int16x8_t vgd = vld1q_s16(p_gd + i);
        int16x8_t vg2 = vsubq_s16(vgs, vshrq_n_s16(vgd, 1));
        int16x8_t vg1 = vaddq_s16(vg2, vgd);
        vst1q_s16(p_gs + i, vg1);
        vst1q_s16(p_gd + i, vg2);
    }
#endif
    for (; i < n; ++i) {
        int32_t gs = p_gs[i], gd = p_gd[i];
        int32_t g2 = gs - (gd >> 1);
        int32_t g1 = g2 + gd;
        p_gs[i] = (int16_t)g1;
        p_gd[i] = (int16_t)g2;
    }
    /* Pass 2: Add back site-aligned 4-neighbor green average + inverse Anscombe LUT */
    for (uint32_t y = 0; y < ph; ++y) {
        const int16_t *g1 = p_gs + (size_t)y * pw;
        const int16_t *g2 = p_gd + (size_t)y * pw;
        const int16_t *g2_up = (y > 0U) ? (p_gd + (size_t)(y - 1U) * pw) : g2;
        const int16_t *g1_dn = (y + 1U < ph) ? (p_gs + (size_t)(y + 1U) * pw) : g1;
        const int16_t *c0 = p_c0 + (size_t)y * pw;
        const int16_t *c1 = p_c1 + (size_t)y * pw;
        uint16_t *r0 = dst + (size_t)(2U * y) * width;
        uint16_t *r1 = r0 + width;
        for (uint32_t x = 0; x < pw; ++x) {
            uint32_t xm = (x > 0U) ? (x - 1U) : 0U;
            uint32_t xp = (x + 1U < pw) ? (x + 1U) : (pw - 1U);
            int32_t g_at_c0, g_at_c1;
            if (!diag_g) {
                g_at_c0 = ((int32_t)g1[x] + g1[xm] + g2[x] + g2_up[x] + 2) >> 2;
                g_at_c1 = ((int32_t)g2[x] + g2[xp] + g1[x] + g1_dn[x] + 2) >> 2;
            } else {
                g_at_c0 = ((int32_t)g1[x] + g1[xp] + g2[x] + g2_up[x] + 2) >> 2;
                g_at_c1 = ((int32_t)g2[x] + g2[xm] + g1[x] + g1_dn[x] + 2) >> 2;
            }
            int32_t z_g1 = (int32_t)g1[x] + z_off;
            int32_t z_g2 = (int32_t)g2[x] + z_off;
            int32_t z_c0 = (int32_t)c0[x] + g_at_c0 + z_off;
            int32_t z_c1 = (int32_t)c1[x] + g_at_c1 + z_off;
            if (z_g1 < lmin) z_g1 = lmin; else if (z_g1 > lmax) z_g1 = lmax;
            if (z_g2 < lmin) z_g2 = lmin; else if (z_g2 > lmax) z_g2 = lmax;
            if (z_c0 < lmin) z_c0 = lmin; else if (z_c0 > lmax) z_c0 = lmax;
            if (z_c1 < lmin) z_c1 = lmin; else if (z_c1 > lmax) z_c1 = lmax;
            if (!diag_g) {
                r0[2U * x]      = ilut[z_c0 - lmin];
                r0[2U * x + 1U] = ilut[z_g1 - lmin];
                r1[2U * x]      = ilut[z_g2 - lmin];
                r1[2U * x + 1U] = ilut[z_c1 - lmin];
            } else {
                r0[2U * x]      = ilut[z_g1 - lmin];
                r0[2U * x + 1U] = ilut[z_c0 - lmin];
                r1[2U * x]      = ilut[z_c1 - lmin];
                r1[2U * x + 1U] = ilut[z_g2 - lmin];
            }
        }
    }
}

static void star_tetrix_fwd_s32(const uint16_t *src, uint32_t width, uint32_t pw, uint32_t ph,
                                uint32_t mask, uint32_t cfa_phase, const int32_t *flut, int32_t z_off,
                                int32_t *p_gs, int32_t *p_gd, int32_t *p_c0, int32_t *p_c1) {
    const int diag_g = (cfa_phase == 1U || cfa_phase == 2U);
    for (uint32_t y = 0; y < ph; ++y) {
        const uint16_t *r0 = src + (size_t)(2U * y) * width, *r1 = r0 + width;
        int32_t *g1 = p_gs + (size_t)y * pw, *g2 = p_gd + (size_t)y * pw;
        int32_t *c0 = p_c0 + (size_t)y * pw, *c1 = p_c1 + (size_t)y * pw;
        for (uint32_t x = 0; x < pw; ++x) {
            if (!diag_g) {
                c0[x] = flut[r0[2U * x] & mask] - z_off; g1[x] = flut[r0[2U * x + 1U] & mask] - z_off;
                g2[x] = flut[r1[2U * x] & mask] - z_off; c1[x] = flut[r1[2U * x + 1U] & mask] - z_off;
            } else {
                g1[x] = flut[r0[2U * x] & mask] - z_off; c0[x] = flut[r0[2U * x + 1U] & mask] - z_off;
                c1[x] = flut[r1[2U * x] & mask] - z_off; g2[x] = flut[r1[2U * x + 1U] & mask] - z_off;
            }
        }
    }
    for (uint32_t y = 0; y < ph; ++y) {
        const int32_t *g1 = p_gs + (size_t)y * pw, *g2 = p_gd + (size_t)y * pw;
        const int32_t *g2_up = (y > 0U) ? (p_gd + (size_t)(y - 1U) * pw) : g2;
        const int32_t *g1_dn = (y + 1U < ph) ? (p_gs + (size_t)(y + 1U) * pw) : g1;
        int32_t *c0 = p_c0 + (size_t)y * pw, *c1 = p_c1 + (size_t)y * pw;
        for (uint32_t x = 0; x < pw; ++x) {
            uint32_t xm = (x > 0U) ? (x - 1U) : 0U, xp = (x + 1U < pw) ? (x + 1U) : (pw - 1U);
            int32_t gc0 = !diag_g ? ((g1[x] + g1[xm] + g2[x] + g2_up[x] + 2) >> 2)
                                  : ((g1[x] + g1[xp] + g2[x] + g2_up[x] + 2) >> 2);
            int32_t gc1 = !diag_g ? ((g2[x] + g2[xp] + g1[x] + g1_dn[x] + 2) >> 2)
                                  : ((g2[x] + g2[xm] + g1[x] + g1_dn[x] + 2) >> 2);
            c0[x] -= gc0; c1[x] -= gc1;
        }
    }
    for (size_t i = 0; i < (size_t)pw * ph; ++i) {
        int32_t g1 = p_gs[i], g2 = p_gd[i];
        int32_t gd = g1 - g2;
        p_gs[i] = g2 + (gd >> 1);
        p_gd[i] = gd;
    }
}

static void star_tetrix_inv_s32(int32_t *p_gs, int32_t *p_gd, const int32_t *p_c0, const int32_t *p_c1,
                                uint32_t width, uint32_t pw, uint32_t ph, uint32_t cfa_phase,
                                const uint16_t *ilut, int32_t lmin, int32_t lmax, int32_t z_off,
                                uint16_t *dst) {
    const int diag_g = (cfa_phase == 1U || cfa_phase == 2U);
    for (size_t i = 0; i < (size_t)pw * ph; ++i) {
        int32_t gs = p_gs[i], gd = p_gd[i];
        int32_t g2 = gs - (gd >> 1);
        p_gs[i] = g2 + gd; p_gd[i] = g2;
    }
    for (uint32_t y = 0; y < ph; ++y) {
        const int32_t *g1 = p_gs + (size_t)y * pw, *g2 = p_gd + (size_t)y * pw;
        const int32_t *g2_up = (y > 0U) ? (p_gd + (size_t)(y - 1U) * pw) : g2;
        const int32_t *g1_dn = (y + 1U < ph) ? (p_gs + (size_t)(y + 1U) * pw) : g1;
        const int32_t *c0 = p_c0 + (size_t)y * pw, *c1 = p_c1 + (size_t)y * pw;
        uint16_t *r0 = dst + (size_t)(2U * y) * width, *r1 = r0 + width;
        for (uint32_t x = 0; x < pw; ++x) {
            uint32_t xm = (x > 0U) ? (x - 1U) : 0U, xp = (x + 1U < pw) ? (x + 1U) : (pw - 1U);
            int32_t gc0 = !diag_g ? ((g1[x] + g1[xm] + g2[x] + g2_up[x] + 2) >> 2)
                                  : ((g1[x] + g1[xp] + g2[x] + g2_up[x] + 2) >> 2);
            int32_t gc1 = !diag_g ? ((g2[x] + g2[xp] + g1[x] + g1_dn[x] + 2) >> 2)
                                  : ((g2[x] + g2[xm] + g1[x] + g1_dn[x] + 2) >> 2);
            int32_t zg1 = g1[x] + z_off, zg2 = g2[x] + z_off, zc0 = c0[x] + gc0 + z_off, zc1 = c1[x] + gc1 + z_off;
            if (zg1 < lmin) zg1 = lmin; else if (zg1 > lmax) zg1 = lmax;
            if (zg2 < lmin) zg2 = lmin; else if (zg2 > lmax) zg2 = lmax;
            if (zc0 < lmin) zc0 = lmin; else if (zc0 > lmax) zc0 = lmax;
            if (zc1 < lmin) zc1 = lmin; else if (zc1 > lmax) zc1 = lmax;
            if (!diag_g) {
                r0[2U*x] = ilut[zc0-lmin]; r0[2U*x+1U] = ilut[zg1-lmin];
                r1[2U*x] = ilut[zg2-lmin]; r1[2U*x+1U] = ilut[zc1-lmin];
            } else {
                r0[2U*x] = ilut[zg1-lmin]; r0[2U*x+1U] = ilut[zc0-lmin];
                r1[2U*x] = ilut[zc1-lmin]; r1[2U*x+1U] = ilut[zg2-lmin];
            }
        }
    }
}

/* ---- Parallel 4-Plane Workers + Persistent Pool ---- */

typedef struct {
    uint32_t pw, ph;
    unsigned levels;
    int use_s16;
    an03_quant_table qt;
    void *plane_buf;
    void *scratch_buf;
    uint8_t *out_buf;
    size_t out_cap;
    size_t out_size;
    const uint8_t *in_buf;
    size_t in_size;
    int status;
} an03_plane_task;

#if defined(GPR_AN03_PTHREADS)
static pthread_mutex_t g_an03_ws_mu = PTHREAD_MUTEX_INITIALIZER;
static int32_t *g_an03_ws_ptr = NULL;
static size_t g_an03_ws_cap_ints = 0;
static int g_an03_ws_in_use = 0;
static uint8_t *g_an03_pay_ptr = NULL;
static size_t g_an03_pay_cap = 0;
static int g_an03_pay_in_use = 0;

static pthread_mutex_t g_an03_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_an03_cv_start = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  g_an03_cv_done  = PTHREAD_COND_INITIALIZER;
static pthread_t g_an03_th[3];
static int g_an03_pool_init = 0, g_an03_pool_stop = 0, g_an03_pool_busy = 0, g_an03_pool_rem = 0;
static uint64_t g_an03_pool_gen = 0;
static an03_plane_task *g_an03_pool_tasks = NULL;
static void *(*g_an03_pool_fn)(void *) = NULL;

static void *an03_pool_worker(void *arg) {
    unsigned idx = (unsigned)(uintptr_t)arg;
    uint64_t my_gen = 0;
    pthread_mutex_lock(&g_an03_pool_mu);
    for (;;) {
        while (!g_an03_pool_stop && g_an03_pool_gen == my_gen)
            pthread_cond_wait(&g_an03_cv_start, &g_an03_pool_mu);
        if (g_an03_pool_stop) break;
        my_gen = g_an03_pool_gen;
        void *(*fn)(void *) = g_an03_pool_fn;
        an03_plane_task *task = &g_an03_pool_tasks[idx];
        pthread_mutex_unlock(&g_an03_pool_mu);
        fn(task);
        pthread_mutex_lock(&g_an03_pool_mu);
        if (--g_an03_pool_rem == 0) pthread_cond_signal(&g_an03_cv_done);
    }
    pthread_mutex_unlock(&g_an03_pool_mu);
    return NULL;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((destructor))
static void an03_cleanup(void) {
    pthread_mutex_lock(&g_an03_pool_mu);
    if (g_an03_pool_init) {
        g_an03_pool_stop = 1;
        pthread_cond_broadcast(&g_an03_cv_start);
        pthread_mutex_unlock(&g_an03_pool_mu);
        for (unsigned i = 0; i < 3; ++i) pthread_join(g_an03_th[i], NULL);
        pthread_mutex_lock(&g_an03_pool_mu);
        g_an03_pool_init = 0;
    }
    pthread_mutex_unlock(&g_an03_pool_mu);
    free(g_an03_ws_ptr); g_an03_ws_ptr = NULL; g_an03_ws_cap_ints = 0;
    free(g_an03_pay_ptr); g_an03_pay_ptr = NULL; g_an03_pay_cap = 0;
}
#endif

static int32_t *acquire_ws(size_t n, int *cached) {
    *cached = 0;
    pthread_mutex_lock(&g_an03_ws_mu);
    if (!g_an03_ws_in_use) {
        if (n > g_an03_ws_cap_ints) {
            int32_t *nb = (int32_t *)realloc(g_an03_ws_ptr, n * sizeof(int32_t));
            if (!nb) { pthread_mutex_unlock(&g_an03_ws_mu); return NULL; }
            g_an03_ws_ptr = nb; g_an03_ws_cap_ints = n;
        }
        g_an03_ws_in_use = 1; *cached = 1;
        int32_t *r = g_an03_ws_ptr;
        pthread_mutex_unlock(&g_an03_ws_mu);
        return r;
    }
    pthread_mutex_unlock(&g_an03_ws_mu);
    return (int32_t *)malloc(n * sizeof(int32_t));
}
static void release_ws(int32_t *p, int cached) {
    if (!p) return;
    if (cached) { pthread_mutex_lock(&g_an03_ws_mu); g_an03_ws_in_use = 0; pthread_mutex_unlock(&g_an03_ws_mu); }
    else free(p);
}
static uint8_t *acquire_pay(size_t n, int *cached) {
    *cached = 0;
    pthread_mutex_lock(&g_an03_ws_mu);
    if (!g_an03_pay_in_use) {
        if (n > g_an03_pay_cap) {
            uint8_t *nb = (uint8_t *)realloc(g_an03_pay_ptr, n);
            if (!nb) { pthread_mutex_unlock(&g_an03_ws_mu); return NULL; }
            g_an03_pay_ptr = nb; g_an03_pay_cap = n;
        }
        g_an03_pay_in_use = 1; *cached = 1;
        uint8_t *r = g_an03_pay_ptr;
        pthread_mutex_unlock(&g_an03_ws_mu);
        return r;
    }
    pthread_mutex_unlock(&g_an03_ws_mu);
    return (uint8_t *)malloc(n);
}
static void release_pay(uint8_t *p, int cached) {
    if (!p) return;
    if (cached) { pthread_mutex_lock(&g_an03_ws_mu); g_an03_pay_in_use = 0; pthread_mutex_unlock(&g_an03_ws_mu); }
    else free(p);
}
#else
static int32_t *acquire_ws(size_t n, int *cached) { *cached = 0; return (int32_t *)malloc(n * sizeof(int32_t)); }
static void release_ws(int32_t *p, int cached) { (void)cached; free(p); }
static uint8_t *acquire_pay(size_t n, int *cached) { *cached = 0; return (uint8_t *)malloc(n); }
static void release_pay(uint8_t *p, int cached) { (void)cached; free(p); }
#endif

static void run_4_planes(an03_plane_task tasks[4], void *(*fn)(void *)) {
#if defined(GPR_AN03_PTHREADS)
    if ((uint64_t)tasks[0].pw * (uint64_t)tasks[0].ph >= 4096ULL) {
        pthread_mutex_lock(&g_an03_pool_mu);
        if (!g_an03_pool_init && !g_an03_pool_stop) {
            int ok = 1; unsigned created = 0;
            for (unsigned i = 0; i < 3; ++i) {
                if (pthread_create(&g_an03_th[i], NULL, an03_pool_worker, (void *)(uintptr_t)(i + 1U)) == 0) created++;
                else { ok = 0; break; }
            }
            if (ok) g_an03_pool_init = 1;
            else {
                g_an03_pool_stop = 1; pthread_cond_broadcast(&g_an03_cv_start);
                pthread_mutex_unlock(&g_an03_pool_mu);
                for (unsigned i = 0; i < created; ++i) pthread_join(g_an03_th[i], NULL);
                pthread_mutex_lock(&g_an03_pool_mu);
                g_an03_pool_stop = 0;
            }
        }
        if (g_an03_pool_init && !g_an03_pool_busy) {
            g_an03_pool_busy = 1; g_an03_pool_tasks = tasks; g_an03_pool_fn = fn;
            g_an03_pool_rem = 3; g_an03_pool_gen++;
            pthread_cond_broadcast(&g_an03_cv_start);
            pthread_mutex_unlock(&g_an03_pool_mu);
            fn(&tasks[0]);
            pthread_mutex_lock(&g_an03_pool_mu);
            while (g_an03_pool_rem > 0) pthread_cond_wait(&g_an03_cv_done, &g_an03_pool_mu);
            g_an03_pool_busy = 0;
            pthread_mutex_unlock(&g_an03_pool_mu);
            return;
        }
        pthread_mutex_unlock(&g_an03_pool_mu);
    }
#endif
    for (unsigned i = 0; i < 4; ++i) fn(&tasks[i]);
}

static void *encode_plane_worker(void *arg) {
    an03_plane_task *t = (an03_plane_task *)arg;
    uint32_t ws[AN03_MAX_LEVELS + 1U], hs[AN03_MAX_LEVELS + 1U];
    ws[0] = t->pw; hs[0] = t->ph;
    for (unsigned lv = 0; lv < t->levels; ++lv) {
        ws[lv + 1U] = (ws[lv] + 1U) >> 1;
        hs[lv + 1U] = (hs[lv] + 1U) >> 1;
    }
    an03_writer bw = { t->out_buf, t->out_cap, 0U, 0ULL, 0U, 0 };
    if (t->use_s16) {
        int16_t *src_plane = (int16_t *)t->plane_buf;
        int16_t *dst_plane = (int16_t *)t->scratch_buf;
        int16_t *ring = dst_plane + (size_t)t->pw * t->ph;
        if (t->levels > 0U && t->pw >= 2U) {
            dwt53_lv0_stream_s16(src_plane, dst_plane, t->pw, t->ph, ring);
            dwt53_2d_fwd_s16(dst_plane, t->pw, t->pw, t->ph, t->levels, ring, 1U);
        } else {
            memcpy(dst_plane, src_plane, (size_t)t->pw * t->ph * sizeof(int16_t));
            dwt53_2d_fwd_s16(dst_plane, t->pw, t->pw, t->ph, t->levels, ring, 0U);
        }
        encode_ll_s16(&bw, dst_plane, t->pw, ws[t->levels], hs[t->levels], t->qt.ll_step);
        for (int lv = (int)t->levels - 1; lv >= 0; --lv) {
            if (lv == 0 && t->qt.drop_lv0) continue;
            uint32_t cw = ws[lv], ch = hs[lv], nw = ws[lv + 1], nh = hs[lv + 1];
            uint32_t hw = cw - nw, hh = ch - nh;
            encode_detail_quad_s16(&bw, dst_plane, t->pw, nw, 0U, hw, nh, t->qt.thresh[lv][0], t->qt.step[lv][0]);
            encode_detail_quad_s16(&bw, dst_plane, t->pw, 0U, nh, nw, hh, t->qt.thresh[lv][1], t->qt.step[lv][1]);
            encode_detail_quad_s16(&bw, dst_plane, t->pw, nw, nh, hw, hh, t->qt.thresh[lv][2], t->qt.step[lv][2]);
        }
    } else {
        int32_t *plane = (int32_t *)t->plane_buf;
        int32_t *scratch = (int32_t *)t->scratch_buf;
        dwt53_2d_fwd_s32(plane, t->pw, t->pw, t->ph, t->levels, scratch);
        encode_ll_s32(&bw, plane, t->pw, ws[t->levels], hs[t->levels], t->qt.ll_step);
        for (int lv = (int)t->levels - 1; lv >= 0; --lv) {
            if (lv == 0 && t->qt.drop_lv0) continue;
            uint32_t cw = ws[lv], ch = hs[lv], nw = ws[lv + 1], nh = hs[lv + 1];
            uint32_t hw = cw - nw, hh = ch - nh;
            encode_detail_quad_s32(&bw, plane, t->pw, nw, 0U, hw, nh, t->qt.thresh[lv][0], t->qt.step[lv][0]);
            encode_detail_quad_s32(&bw, plane, t->pw, 0U, nh, nw, hh, t->qt.thresh[lv][1], t->qt.step[lv][1]);
            encode_detail_quad_s32(&bw, plane, t->pw, nw, nh, hw, hh, t->qt.thresh[lv][2], t->qt.step[lv][2]);
        }
    }
    bw_finish(&bw);
    if (bw.overflow) { t->status = GPR_AN_BUFFER_TOO_SMALL; return NULL; }
    t->out_size = bw.pos;
    t->status = GPR_AN_OK;
    return NULL;
}

static void *decode_plane_worker(void *arg) {
    an03_plane_task *t = (an03_plane_task *)arg;
    uint32_t ws[AN03_MAX_LEVELS + 1U], hs[AN03_MAX_LEVELS + 1U];
    ws[0] = t->pw; hs[0] = t->ph;
    for (unsigned lv = 0; lv < t->levels; ++lv) {
        ws[lv + 1U] = (ws[lv] + 1U) >> 1;
        hs[lv + 1U] = (hs[lv] + 1U) >> 1;
    }
    an03_reader br = { t->in_buf, t->in_size, 0U, 0ULL, 0U, 0 };
    int rc = GPR_AN_OK;
    if (t->use_s16) {
        int16_t *plane = (int16_t *)t->plane_buf;
        int16_t *scratch = (int16_t *)t->scratch_buf;
        memset(plane, 0, (size_t)t->pw * t->ph * sizeof(int16_t));
        rc = decode_ll_s16(&br, plane, t->pw, ws[t->levels], hs[t->levels], t->qt.ll_step);
        for (int lv = (int)t->levels - 1; lv >= 0 && rc == GPR_AN_OK; --lv) {
            if (lv == 0 && t->qt.drop_lv0) continue;
            uint32_t cw = ws[lv], ch = hs[lv], nw = ws[lv + 1], nh = hs[lv + 1];
            uint32_t hw = cw - nw, hh = ch - nh;
            rc = decode_detail_quad_s16(&br, plane, t->pw, nw, 0U, hw, nh, t->qt.thresh[lv][0], t->qt.step[lv][0]);
            if (rc == GPR_AN_OK) rc = decode_detail_quad_s16(&br, plane, t->pw, 0U, nh, nw, hh, t->qt.thresh[lv][1], t->qt.step[lv][1]);
            if (rc == GPR_AN_OK) rc = decode_detail_quad_s16(&br, plane, t->pw, nw, nh, hw, hh, t->qt.thresh[lv][2], t->qt.step[lv][2]);
        }
        if (rc == GPR_AN_OK && (br.corrupt || br.pos != t->in_size || br.nbits >= 8U ||
            (br.nbits > 0U && (br.bitbuf & ((1ULL << br.nbits) - 1ULL)) != 0ULL))) rc = GPR_AN_CORRUPT;
        if (rc == GPR_AN_OK) dwt53_2d_inv_s16(plane, t->pw, t->pw, t->ph, t->levels, scratch);
    } else {
        int32_t *plane = (int32_t *)t->plane_buf;
        int32_t *scratch = (int32_t *)t->scratch_buf;
        memset(plane, 0, (size_t)t->pw * t->ph * sizeof(int32_t));
        rc = decode_ll_s32(&br, plane, t->pw, ws[t->levels], hs[t->levels], t->qt.ll_step);
        for (int lv = (int)t->levels - 1; lv >= 0 && rc == GPR_AN_OK; --lv) {
            if (lv == 0 && t->qt.drop_lv0) continue;
            uint32_t cw = ws[lv], ch = hs[lv], nw = ws[lv + 1], nh = hs[lv + 1];
            uint32_t hw = cw - nw, hh = ch - nh;
            rc = decode_detail_quad_s32(&br, plane, t->pw, nw, 0U, hw, nh, t->qt.thresh[lv][0], t->qt.step[lv][0]);
            if (rc == GPR_AN_OK) rc = decode_detail_quad_s32(&br, plane, t->pw, 0U, nh, nw, hh, t->qt.thresh[lv][1], t->qt.step[lv][1]);
            if (rc == GPR_AN_OK) rc = decode_detail_quad_s32(&br, plane, t->pw, nw, nh, hw, hh, t->qt.thresh[lv][2], t->qt.step[lv][2]);
        }
        if (rc == GPR_AN_OK && (br.corrupt || br.pos != t->in_size || br.nbits >= 8U ||
            (br.nbits > 0U && (br.bitbuf & ((1ULL << br.nbits) - 1ULL)) != 0ULL))) rc = GPR_AN_CORRUPT;
        if (rc == GPR_AN_OK) dwt53_2d_inv_s32(plane, t->pw, t->pw, t->ph, t->levels, scratch);
    }
    t->status = rc;
    return NULL;
}

static int an03_encode_impl(const uint16_t *pixels, uint32_t width, uint32_t height,
                            uint32_t sample_bits, uint32_t cfa_phase, uint32_t caq_mode,
                            const gpr_anscombe_params *params,
                            uint8_t *out, size_t out_capacity, size_t *out_size,
                            int single_thread) {
    if (!pixels || !params || !out || !out_size || cfa_phase > 3U || caq_mode > GPR_AN03_CAQ_HIGH) return GPR_AN_BAD_ARG;
    if (!valid_dims(width, height, sample_bits) || !params_valid(params, sample_bits)) return GPR_AN_BAD_ARG;
    if (out_capacity <= GPR_BAYER_AN03_HEADER_BYTES + 16U) return GPR_AN_BUFFER_TOO_SMALL;

    int32_t stack_fwd_lut[4096];
    const uint32_t lut_len = (1U << sample_bits);
    const uint32_t mask = (sample_bits == 16) ? 0xFFFFU : (lut_len - 1U);
    int32_t *fwd_lut = (lut_len <= 4096U) ? stack_fwd_lut : (int32_t *)malloc((size_t)lut_len * sizeof(int32_t));
    if (!fwd_lut) return GPR_AN_NOMEM;

    const double alpha = (double)params->gain_alpha;
    const double rsig = (double)params->read_sigma;
    const double c_const = 0.375 * alpha * alpha + rsig * rsig;
    const double z0 = (2.0 / alpha) * sqrt(c_const);
    for (uint32_t r = 0; r < lut_len; ++r) {
        double y = (double)r - (double)params->black_level;
        double z = (y >= 0.0) ? ((2.0 / alpha) * sqrt(alpha * y + c_const)) : (z0 + y / rsig);
        fwd_lut[r] = (int32_t)llround(z * AN03_FP_SCALE);
    }
    const int32_t z_offset = fwd_lut[0];
    const int32_t z_span = fwd_lut[lut_len - 1U] - z_offset;
    const int use_s16 = (z_span >= 0 && z_span <= 3000) ? 1 : 0;

    const uint32_t pw = width >> 1, ph = height >> 1;
    const uint32_t max_dim = (pw > ph) ? pw : ph;
    const unsigned levels = choose_levels(pw, ph);

    const size_t plane_elems = (size_t)pw * ph;
    const size_t scratch_elems_s16 = plane_elems + (size_t)ph * AN03_VTILE_W + (size_t)max_dim * 6U;
    const size_t per_plane_ints = use_s16
        ? ((plane_elems + scratch_elems_s16 + 1U) / 2U)
        : (plane_elems * 2U + (size_t)max_dim * 2U);

    int ws_cached = 0;
    int32_t *ws_base = acquire_ws(per_plane_ints * 4U, &ws_cached);
    if (!ws_base) { if (fwd_lut != stack_fwd_lut) free(fwd_lut); return GPR_AN_NOMEM; }

    uint8_t *dst_pay = out + GPR_BAYER_AN03_HEADER_BYTES;
    const size_t full_max = gpr_bayer_an03_max_bytes(width, height, sample_bits);
    uint8_t *scratch_planes = NULL;
    int pay_cached = 0;
    size_t plane_cap = 0;
    if (out_capacity >= full_max) {
        plane_cap = (out_capacity - GPR_BAYER_AN03_HEADER_BYTES) / 4U;
    } else {
        plane_cap = full_max / 4U + 256U;
        scratch_planes = acquire_pay(plane_cap * 4U, &pay_cached);
        if (!scratch_planes) {
            release_ws(ws_base, ws_cached);
            if (fwd_lut != stack_fwd_lut) free(fwd_lut);
            return GPR_AN_NOMEM;
        }
    }

    an03_plane_task tasks[4];
    memset(tasks, 0, sizeof(tasks));
    for (unsigned c = 0; c < 4; ++c) {
        tasks[c].pw = pw; tasks[c].ph = ph; tasks[c].levels = levels; tasks[c].use_s16 = use_s16;
        build_plane_quant_table(params->step_sigma, levels, c, caq_mode, &tasks[c].qt);
        if (use_s16) {
            int16_t *base16 = (int16_t *)(ws_base + c * per_plane_ints);
            tasks[c].plane_buf = base16;
            tasks[c].scratch_buf = base16 + plane_elems;
        } else {
            int32_t *base32 = ws_base + c * per_plane_ints;
            tasks[c].plane_buf = base32;
            tasks[c].scratch_buf = base32 + plane_elems;
        }
        tasks[c].out_buf = (scratch_planes ? scratch_planes : dst_pay) + c * plane_cap;
        tasks[c].out_cap = plane_cap;
    }

    if (use_s16) {
        star_tetrix_fwd_s16(pixels, width, pw, ph, mask, cfa_phase, fwd_lut, z_offset,
                            (int16_t *)tasks[0].plane_buf, (int16_t *)tasks[1].plane_buf,
                            (int16_t *)tasks[2].plane_buf, (int16_t *)tasks[3].plane_buf,
                            single_thread);
    } else {
        star_tetrix_fwd_s32(pixels, width, pw, ph, mask, cfa_phase, fwd_lut, z_offset,
                            (int32_t *)tasks[0].plane_buf, (int32_t *)tasks[1].plane_buf,
                            (int32_t *)tasks[2].plane_buf, (int32_t *)tasks[3].plane_buf);
    }
    if (fwd_lut != stack_fwd_lut) free(fwd_lut);

    if (single_thread) {
        for (unsigned c = 0; c < 4; ++c) encode_plane_worker(&tasks[c]);
    } else {
        run_4_planes(tasks, encode_plane_worker);
    }
    release_ws(ws_base, ws_cached);

    size_t total_payload = 0;
    for (unsigned c = 0; c < 4; ++c) {
        if (tasks[c].status != GPR_AN_OK) {
            int st = tasks[c].status;
            release_pay(scratch_planes, pay_cached);
            return st;
        }
        total_payload += tasks[c].out_size;
    }
    if (GPR_BAYER_AN03_HEADER_BYTES + total_payload > out_capacity) {
        release_pay(scratch_planes, pay_cached);
        return GPR_AN_BUFFER_TOO_SMALL;
    }
    size_t off = 0;
    for (unsigned c = 0; c < 4; ++c) {
        if (dst_pay + off != tasks[c].out_buf) memmove(dst_pay + off, tasks[c].out_buf, tasks[c].out_size);
        off += tasks[c].out_size;
    }
    release_pay(scratch_planes, pay_cached);

    memset(out, 0, GPR_BAYER_AN03_HEADER_BYTES);
    memcpy(out, GPR_BAYER_AN03_MAGIC, 4);
    out[4] = (uint8_t)((caq_mode > 0U) ? AN03_VERSION_CAQ : AN03_VERSION);
    out[5] = (uint8_t)sample_bits;
    out[6] = (uint8_t)levels;
    out[7] = (uint8_t)((cfa_phase & 3U) | ((caq_mode & 3U) << 2));
    put_u32_le(out + 8, width);
    put_u32_le(out + 12, height);
    put_u32_le(out + 16, params->black_level);
    put_u32_le(out + 20, params->white_level);
    put_f32_le(out + 24, params->gain_alpha);
    put_f32_le(out + 28, params->read_sigma);
    put_f32_le(out + 32, params->step_sigma);
    put_u32_le(out + 36, (uint32_t)z_offset);
    for (unsigned c = 0; c < 4; ++c) put_u32_le(out + 40 + c * 4U, (uint32_t)tasks[c].out_size);
    put_u32_le(out + 56, gpr_gvid_crc32(0, out, 56));
    put_u32_le(out + 60, gpr_gvid_crc32(0, dst_pay, total_payload));

    *out_size = GPR_BAYER_AN03_HEADER_BYTES + total_payload;
    return GPR_AN_OK;
}

int gpr_bayer_an03_encode_ex(const uint16_t *pixels, uint32_t width, uint32_t height,
                             uint32_t sample_bits, uint32_t cfa_phase, uint32_t caq_mode,
                             const gpr_anscombe_params *params,
                             uint8_t *out, size_t out_capacity, size_t *out_size,
                             int single_thread) {
    return an03_encode_impl(pixels, width, height, sample_bits, cfa_phase, caq_mode, params, out, out_capacity, out_size, single_thread);
}

int gpr_bayer_an03_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                          uint32_t sample_bits, uint32_t cfa_phase,
                          const gpr_anscombe_params *params,
                          uint8_t *out, size_t out_capacity, size_t *out_size) {
    return an03_encode_impl(pixels, width, height, sample_bits, cfa_phase, GPR_AN03_CAQ_OFF, params, out, out_capacity, out_size, 0);
}

int gpr_bayer_an03_encode_st(const uint16_t *pixels, uint32_t width, uint32_t height,
                             uint32_t sample_bits, uint32_t cfa_phase,
                             const gpr_anscombe_params *params,
                             uint8_t *out, size_t out_capacity, size_t *out_size) {
    return an03_encode_impl(pixels, width, height, sample_bits, cfa_phase, GPR_AN03_CAQ_OFF, params, out, out_capacity, out_size, 1);
}

int gpr_bayer_an03_decode(const uint8_t *in, size_t in_size,
                          uint16_t *out_pixels, uint32_t expected_width,
                          uint32_t expected_height, uint32_t expected_sample_bits) {
    if (!in || !out_pixels) return GPR_AN_BAD_ARG;
    if (!valid_dims(expected_width, expected_height, expected_sample_bits)) return GPR_AN_BAD_ARG;
    if (in_size <= GPR_BAYER_AN03_HEADER_BYTES) return GPR_AN_CORRUPT;
    if (memcmp(in, GPR_BAYER_AN03_MAGIC, 4) != 0) return GPR_AN_CORRUPT;
    if (gpr_gvid_crc32(0, in, 56) != get_u32_le(in + 56)) return GPR_AN_CORRUPT;
    const uint8_t version = in[4];
    if ((version != AN03_VERSION && version != AN03_VERSION_CAQ) ||
        in[5] != (uint8_t)expected_sample_bits) return GPR_AN_CORRUPT;
    if (version == AN03_VERSION && in[7] > 3U) return GPR_AN_CORRUPT;
    if (version == AN03_VERSION_CAQ && (in[7] & 0xF0U) != 0U) return GPR_AN_CORRUPT;
    unsigned levels = in[6];
    uint32_t cfa_phase = in[7] & 3U;
    uint32_t caq_mode  = (version >= AN03_VERSION_CAQ) ? ((in[7] >> 2) & 3U) : 0U;
    if (caq_mode > GPR_AN03_CAQ_HIGH) return GPR_AN_CORRUPT;
    if (levels > AN03_MAX_LEVELS || levels != choose_levels(expected_width >> 1, expected_height >> 1)) return GPR_AN_CORRUPT;
    if (get_u32_le(in + 8) != expected_width || get_u32_le(in + 12) != expected_height) return GPR_AN_CORRUPT;

    gpr_anscombe_params p;
    p.black_level = get_u32_le(in + 16);
    p.white_level = get_u32_le(in + 20);
    p.gain_alpha  = get_f32_le(in + 24);
    p.read_sigma  = get_f32_le(in + 28);
    p.step_sigma  = get_f32_le(in + 32);
    if (!params_valid(&p, expected_sample_bits)) return GPR_AN_CORRUPT;

    int32_t z_offset = (int32_t)get_u32_le(in + 36);
    size_t plane_sz[4], sum_sz = 0;
    for (unsigned c = 0; c < 4; ++c) {
        plane_sz[c] = (size_t)get_u32_le(in + 40 + c * 4U);
        if (plane_sz[c] == 0U || plane_sz[c] > in_size - GPR_BAYER_AN03_HEADER_BYTES - sum_sz) return GPR_AN_CORRUPT;
        sum_sz += plane_sz[c];
    }
    if (GPR_BAYER_AN03_HEADER_BYTES + sum_sz != in_size) return GPR_AN_CORRUPT;
    const uint8_t *pay = in + GPR_BAYER_AN03_HEADER_BYTES;
    if (gpr_gvid_crc32(0, pay, sum_sz) != get_u32_le(in + 60)) return GPR_AN_CORRUPT;

    const uint32_t max_val = (expected_sample_bits == 16) ? 65535U : ((1U << expected_sample_bits) - 1U);
    const double alpha = (double)p.gain_alpha, rsig = (double)p.read_sigma;
    const double c_const = 0.375 * alpha * alpha + rsig * rsig;
    const double z0 = (2.0 / alpha) * sqrt(c_const);
    double y_lo = -(double)p.black_level, y_hi = (double)max_val - (double)p.black_level;
    int32_t z_fp_min = (int32_t)llround((z0 + y_lo / rsig) * AN03_FP_SCALE) - 256;
    int32_t z_fp_max = (int32_t)llround(((2.0 / alpha) * sqrt(alpha * (y_hi > 0.0 ? y_hi : 0.0) + c_const)) * AN03_FP_SCALE) + 256;
    if (z_fp_max <= z_fp_min || (int64_t)z_fp_max - (int64_t)z_fp_min > 2000000LL) return GPR_AN_CORRUPT;

    an03_quant_table qt0;
    build_plane_quant_table(p.step_sigma, levels, 0U, caq_mode, &qt0);
    uint16_t *inv_lut = (uint16_t *)malloc((size_t)(z_fp_max - z_fp_min + 1) * sizeof(uint16_t));
    if (!inv_lut) return GPR_AN_NOMEM;
    const double var_bias = 0.25 * alpha * qt0.eta_removed_var;
    for (int32_t zf = z_fp_min; zf <= z_fp_max; ++zf) {
        double zh = (double)zf * AN03_INV_FP_SCALE;
        double yh = (zh >= z0) ? (((0.5 * alpha * zh) * (0.5 * alpha * zh) - c_const) / alpha + var_bias) : ((zh - z0) * rsig);
        long long rec = llround(yh + (double)p.black_level);
        if (rec < 0LL) rec = 0LL;
        if (rec > (long long)max_val) rec = (long long)max_val;
        inv_lut[zf - z_fp_min] = (uint16_t)rec;
    }

    const int use_s16 = ((z_fp_max - z_fp_min) <= 3512) ? 1 : 0;
    const uint32_t pw = expected_width >> 1, ph = expected_height >> 1;
    const uint32_t max_dim = (pw > ph) ? pw : ph;
    const size_t plane_elems = (size_t)pw * ph;
    const size_t scratch_elems_s16 = plane_elems + (size_t)ph * AN03_VTILE_W + (size_t)max_dim * 6U;
    const size_t per_plane_ints = use_s16
        ? ((plane_elems + scratch_elems_s16 + 1U) / 2U)
        : (plane_elems * 2U + (size_t)max_dim * 2U);

    int ws_cached = 0;
    int32_t *ws_base = acquire_ws(per_plane_ints * 4U, &ws_cached);
    if (!ws_base) { free(inv_lut); return GPR_AN_NOMEM; }

    an03_plane_task tasks[4];
    memset(tasks, 0, sizeof(tasks));
    size_t poff = 0;
    for (unsigned c = 0; c < 4; ++c) {
        tasks[c].pw = pw; tasks[c].ph = ph; tasks[c].levels = levels; tasks[c].use_s16 = use_s16;
        build_plane_quant_table(p.step_sigma, levels, c, caq_mode, &tasks[c].qt);
        if (use_s16) {
            int16_t *base16 = (int16_t *)(ws_base + c * per_plane_ints);
            tasks[c].plane_buf = base16;
            tasks[c].scratch_buf = base16 + plane_elems;
        } else {
            int32_t *base32 = ws_base + c * per_plane_ints;
            tasks[c].plane_buf = base32;
            tasks[c].scratch_buf = base32 + plane_elems;
        }
        tasks[c].in_buf = pay + poff;
        tasks[c].in_size = plane_sz[c];
        poff += plane_sz[c];
    }

    run_4_planes(tasks, decode_plane_worker);

    int final_rc = GPR_AN_OK;
    for (unsigned c = 0; c < 4; ++c) {
        if (tasks[c].status != GPR_AN_OK) { final_rc = tasks[c].status; break; }
    }
    if (final_rc == GPR_AN_OK) {
        if (use_s16) {
            star_tetrix_inv_s16((int16_t *)tasks[0].plane_buf, (int16_t *)tasks[1].plane_buf,
                                (const int16_t *)tasks[2].plane_buf, (const int16_t *)tasks[3].plane_buf,
                                expected_width, pw, ph, cfa_phase, inv_lut, z_fp_min, z_fp_max, z_offset, out_pixels);
        } else {
            star_tetrix_inv_s32((int32_t *)tasks[0].plane_buf, (int32_t *)tasks[1].plane_buf,
                                (const int32_t *)tasks[2].plane_buf, (const int32_t *)tasks[3].plane_buf,
                                expected_width, pw, ph, cfa_phase, inv_lut, z_fp_min, z_fp_max, z_offset, out_pixels);
        }
    }
    release_ws(ws_base, ws_cached);
    free(inv_lut);
    return final_rc;
}
