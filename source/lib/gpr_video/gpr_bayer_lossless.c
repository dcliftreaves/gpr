/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_bayer_lossless.h"
#include "gpr_gvid.h"
#include <string.h>

#define BL_ESCAPE_LIMIT 24U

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

static int valid_dims(uint32_t w, uint32_t h, uint32_t bits) {
    if (w < 2 || h < 2 || w > GPR_GVID_MAX_DIMENSION || h > GPR_GVID_MAX_DIMENSION)
        return 0;
    if ((uint64_t)w * (uint64_t)h > GPR_GVID_MAX_PIXELS)
        return 0;
    if (bits != 12 && bits != 14 && bits != 16)
        return 0;
    return 1;
}

size_t gpr_bayer_lossless_max_bytes(uint32_t width, uint32_t height, uint32_t sample_bits) {
    if (!valid_dims(width, height, sample_bits)) return 0;
    /* Worst case per sample is BL_ESCAPE_LIMIT + sample_bits <= 40 bits = 5 bytes. */
    uint64_t pixels = (uint64_t)width * (uint64_t)height;
    uint64_t worst_bits = pixels * (BL_ESCAPE_LIMIT + sample_bits) + 64;
    return (size_t)GPR_BAYER_LOSSLESS_HEADER_BYTES + (size_t)((worst_bits + 7) / 8);
}

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    uint64_t bitbuf;
    unsigned nbits;
    int overflow;
} bl_writer;

static inline void bw_flush(bl_writer *w) {
    while (w->nbits >= 8) {
        if (w->pos >= w->cap) { w->overflow = 1; return; }
        w->nbits -= 8;
        w->buf[w->pos++] = (uint8_t)(w->bitbuf >> w->nbits);
    }
}

static inline void bw_put(bl_writer *w, uint32_t val, unsigned n) {
    w->bitbuf = (w->bitbuf << n) | (uint64_t)(val & ((1ULL << n) - 1ULL));
    w->nbits += n;
    if (w->nbits >= 32) bw_flush(w);
}

static inline void bw_finish(bl_writer *w) {
    bw_flush(w);
    if (w->nbits > 0) {
        if (w->pos >= w->cap) { w->overflow = 1; return; }
        w->buf[w->pos++] = (uint8_t)(w->bitbuf << (8 - w->nbits));
        w->nbits = 0;
    }
}

typedef struct {
    const uint8_t *buf;
    size_t size;
    size_t pos;
    uint64_t bitbuf;
    unsigned nbits;
    int underflow;
} bl_reader;

static inline void br_fill(bl_reader *r) {
    while (r->nbits <= 56 && r->pos < r->size) {
        r->bitbuf = (r->bitbuf << 8) | r->buf[r->pos++];
        r->nbits += 8;
    }
}

static inline uint32_t br_get(bl_reader *r, unsigned n) {
    if (n == 0) return 0;
    if (r->nbits < n) br_fill(r);
    if (r->nbits < n) { r->underflow = 1; return 0; }
    r->nbits -= n;
    return (uint32_t)((r->bitbuf >> r->nbits) & ((1ULL << n) - 1ULL));
}

static inline uint32_t br_unary_ones(bl_reader *r) {
    uint32_t q = 0;
    while (q < BL_ESCAPE_LIMIT) {
        if (r->nbits == 0) br_fill(r);
        if (r->nbits == 0) { r->underflow = 1; return BL_ESCAPE_LIMIT; }
        r->nbits--;
        if (((r->bitbuf >> r->nbits) & 1ULL) == 0) return q;
        q++;
    }
    return BL_ESCAPE_LIMIT;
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

static inline unsigned rice_k(uint32_t acc, uint32_t cnt) {
    unsigned k = 0;
    while ((cnt << k) < acc && k < 15) k++;
    return k;
}

int gpr_bayer_lossless_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                              uint32_t sample_bits, uint8_t *out, size_t out_capacity,
                              size_t *out_size) {
    if (!pixels || !out || !out_size || !valid_dims(width, height, sample_bits))
        return GPR_BL_BAD_ARG;
    if (out_capacity < GPR_BAYER_LOSSLESS_HEADER_BYTES + 8)
        return GPR_BL_BUFFER_TOO_SMALL;

    const uint32_t mask = (sample_bits == 16) ? 0xFFFFU : ((1U << sample_bits) - 1U);
    const int32_t half = (int32_t)(1U << (sample_bits - 1));
    const int32_t range = (int32_t)(1U << sample_bits);

    uint32_t crc = gpr_gvid_crc32(0, pixels, (size_t)width * (size_t)height * sizeof(uint16_t));
    memcpy(out, GPR_BAYER_LOSSLESS_MAGIC, 4);
    put_u32_le(out + 4, width);
    put_u32_le(out + 8, height);
    put_u32_le(out + 12, sample_bits);
    put_u32_le(out + 16, 0); /* flags = 0 (MED + adaptive Rice) */
    put_u32_le(out + 20, crc);

    bl_writer w = { out + GPR_BAYER_LOSSLESS_HEADER_BYTES,
                    out_capacity - GPR_BAYER_LOSSLESS_HEADER_BYTES, 0, 0, 0, 0 };

    uint32_t acc[4] = { 32, 32, 32, 32 };
    uint32_t cnt[4] = { 1, 1, 1, 1 };

    for (uint32_t y = 0; y < height; ++y) {
        const uint16_t *row = pixels + (size_t)y * width;
        const uint16_t *row_up = (y >= 2) ? (pixels + (size_t)(y - 2) * width) : NULL;
        unsigned phase_row = (y & 1U) << 1;

        for (uint32_t x = 0; x < width; ++x) {
            uint32_t raw_val = row[x];
            if (sample_bits < 16 && (raw_val & ~mask))
                return GPR_BL_BAD_ARG;
            int32_t pred;
            if (y < 2) {
                pred = (x >= 2) ? (int32_t)row[x - 2] : 0;
            } else if (x < 2) {
                pred = (int32_t)row_up[x];
            } else {
                pred = med_predict((int32_t)row[x - 2], (int32_t)row_up[x], (int32_t)row_up[x - 2]);
            }

            int32_t diff = (int32_t)raw_val - pred;
            if (diff >= half) diff -= range;
            else if (diff < -half) diff += range;

            uint32_t u = zigzag_encode(diff);
            unsigned ph = phase_row | (x & 1U);
            unsigned k = rice_k(acc[ph], cnt[ph]);
            uint32_t q = u >> k;

            if (q < BL_ESCAPE_LIMIT) {
                if (q > 0) bw_put(&w, (1U << q) - 1U, q);
                bw_put(&w, 0, 1);
                if (k > 0) bw_put(&w, u & ((1U << k) - 1U), k);
            } else {
                bw_put(&w, (1U << BL_ESCAPE_LIMIT) - 1U, BL_ESCAPE_LIMIT);
                bw_put(&w, raw_val, sample_bits);
            }

            acc[ph] += u;
            cnt[ph]++;
            if (cnt[ph] >= 64) {
                acc[ph] >>= 1;
                cnt[ph] >>= 1;
            }
            if (w.overflow) return GPR_BL_BUFFER_TOO_SMALL;
        }
    }

    bw_finish(&w);
    if (w.overflow) return GPR_BL_BUFFER_TOO_SMALL;
    *out_size = GPR_BAYER_LOSSLESS_HEADER_BYTES + w.pos;
    return GPR_BL_OK;
}

int gpr_bayer_lossless_decode(const uint8_t *in, size_t in_size,
                              uint16_t *out_pixels, uint32_t expected_width,
                              uint32_t expected_height, uint32_t expected_sample_bits) {
    if (!in || !out_pixels)
        return GPR_BL_BAD_ARG;
    if (in_size < GPR_BAYER_LOSSLESS_HEADER_BYTES)
        return GPR_BL_CORRUPT;
    if (memcmp(in, GPR_BAYER_LOSSLESS_MAGIC, 4) != 0)
        return GPR_BL_CORRUPT;

    uint32_t width = get_u32_le(in + 4);
    uint32_t height = get_u32_le(in + 8);
    uint32_t sample_bits = get_u32_le(in + 12);
    uint32_t flags = get_u32_le(in + 16);
    uint32_t expected_crc = get_u32_le(in + 20);

    if (flags != 0 || !valid_dims(width, height, sample_bits))
        return GPR_BL_CORRUPT;
    if (width != expected_width || height != expected_height || sample_bits != expected_sample_bits)
        return GPR_BL_CORRUPT;

    const uint32_t mask = (sample_bits == 16) ? 0xFFFFU : ((1U << sample_bits) - 1U);
    bl_reader r = { in + GPR_BAYER_LOSSLESS_HEADER_BYTES,
                    in_size - GPR_BAYER_LOSSLESS_HEADER_BYTES, 0, 0, 0, 0 };

    uint32_t acc[4] = { 32, 32, 32, 32 };
    uint32_t cnt[4] = { 1, 1, 1, 1 };

    for (uint32_t y = 0; y < height; ++y) {
        uint16_t *row = out_pixels + (size_t)y * width;
        const uint16_t *row_up = (y >= 2) ? (out_pixels + (size_t)(y - 2) * width) : NULL;
        unsigned phase_row = (y & 1U) << 1;

        for (uint32_t x = 0; x < width; ++x) {
            int32_t pred;
            if (y < 2) {
                pred = (x >= 2) ? (int32_t)row[x - 2] : 0;
            } else if (x < 2) {
                pred = (int32_t)row_up[x];
            } else {
                pred = med_predict((int32_t)row[x - 2], (int32_t)row_up[x], (int32_t)row_up[x - 2]);
            }

            unsigned ph = phase_row | (x & 1U);
            unsigned k = rice_k(acc[ph], cnt[ph]);
            uint32_t q = br_unary_ones(&r);
            uint32_t raw_val;
            uint32_t u;

            if (q < BL_ESCAPE_LIMIT) {
                uint32_t rem = br_get(&r, k);
                u = (q << k) | rem;
                int32_t diff = zigzag_decode(u);
                raw_val = (uint32_t)(pred + diff) & mask;
            } else {
                raw_val = br_get(&r, sample_bits);
                int32_t diff = (int32_t)raw_val - pred;
                int32_t half = (int32_t)(1U << (sample_bits - 1));
                int32_t range = (int32_t)(1U << sample_bits);
                if (diff >= half) diff -= range;
                else if (diff < -half) diff += range;
                u = zigzag_encode(diff);
            }
            if (r.underflow) return GPR_BL_CORRUPT;

            row[x] = (uint16_t)raw_val;
            acc[ph] += u;
            cnt[ph]++;
            if (cnt[ph] >= 64) {
                acc[ph] >>= 1;
                cnt[ph] >>= 1;
            }
        }
    }

    /* Verify no unconsumed trailing bytes and all trailing padding bits are zero. */
    if (r.pos != r.size || r.nbits >= 8)
        return GPR_BL_CORRUPT;
    if (r.nbits > 0 && (r.bitbuf & ((1ULL << r.nbits) - 1ULL)) != 0)
        return GPR_BL_CORRUPT;

    uint32_t actual_crc = gpr_gvid_crc32(0, out_pixels, (size_t)width * (size_t)height * sizeof(uint16_t));
    if (actual_crc != expected_crc)
        return GPR_BL_CORRUPT;
    return GPR_BL_OK;
}
