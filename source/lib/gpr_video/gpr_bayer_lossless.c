/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_bayer_lossless.h"
#include "gpr_gvid.h"
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <pthread.h>
#define GPR_BL_PTHREADS 1
#endif

#define BL_ESCAPE_LIMIT 24U
#define BL_FLAG_SERIAL 0U
#define BL_FLAG_PARALLEL_PLANES 1U
#define BL_PARALLEL_HEADER_BYTES (GPR_BAYER_LOSSLESS_HEADER_BYTES + 16U)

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
    uint64_t pixels = (uint64_t)width * (uint64_t)height;
    uint64_t worst_bits = pixels * (BL_ESCAPE_LIMIT + sample_bits) + 256;
    return (size_t)BL_PARALLEL_HEADER_BYTES + (size_t)((worst_bits + 7) / 8) + 64;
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

/* Parallel 4-plane worker context (one worker per CFA phase 0..3). */
typedef struct {
    const uint16_t *src;
    uint16_t *dst;
    const uint16_t *lut;
    uint32_t width;
    uint32_t height;
    uint32_t input_bits;
    uint32_t sample_bits;
    unsigned phase;
    uint8_t *buf;
    const uint8_t *in_buf;
    size_t cap;
    size_t size;
    int status;
} plane_task;

static void *encode_plane_worker(void *arg) {
    plane_task *t = (plane_task *)arg;
    const uint32_t in_mask = (t->input_bits == 16) ? 0xFFFFU : ((1U << t->input_bits) - 1U);
    const int32_t half = (int32_t)(1U << (t->sample_bits - 1));
    const int32_t range = (int32_t)(1U << t->sample_bits);
    const uint32_t y0 = (t->phase >> 1) & 1U;
    const uint32_t x0 = t->phase & 1U;
    const uint32_t pw = (t->width - x0 + 1U) / 2U;

    uint16_t *prev_row = t->lut ? (uint16_t *)malloc(pw * sizeof(uint16_t)) : NULL;
    uint16_t *curr_row = t->lut ? (uint16_t *)malloc(pw * sizeof(uint16_t)) : NULL;
    if (t->lut && (!prev_row || !curr_row)) {
        free(prev_row); free(curr_row);
        t->status = GPR_BL_NOMEM;
        return NULL;
    }

    bl_writer w = { t->buf, t->cap, 0, 0, 0, 0 };
    uint32_t acc = 32, cnt = 1;
    int has_prev = 0;

    for (uint32_t y = y0; y < t->height; y += 2) {
        const uint16_t *row = t->src + (size_t)y * t->width;
        const uint16_t *row_up = (y >= 2) ? (t->src + (size_t)(y - 2) * t->width) : NULL;
        uint32_t px = 0;
        for (uint32_t x = x0; x < t->width; x += 2, ++px) {
            uint32_t src_val = row[x];
            if (t->input_bits < 16 && (src_val & ~in_mask)) {
                free(prev_row); free(curr_row);
                t->status = GPR_BL_BAD_ARG;
                return NULL;
            }
            uint32_t val = t->lut ? t->lut[src_val] : src_val;
            int32_t pred;
            if (t->lut) {
                curr_row[px] = (uint16_t)val;
                if (!has_prev) {
                    pred = (px > 0) ? (int32_t)curr_row[px - 1] : 0;
                } else if (px == 0) {
                    pred = (int32_t)prev_row[0];
                } else {
                    pred = med_predict((int32_t)curr_row[px - 1], (int32_t)prev_row[px], (int32_t)prev_row[px - 1]);
                }
            } else {
                if (!row_up) {
                    pred = (x >= 2) ? (int32_t)row[x - 2] : 0;
                } else if (x < 2) {
                    pred = (int32_t)row_up[x];
                } else {
                    pred = med_predict((int32_t)row[x - 2], (int32_t)row_up[x], (int32_t)row_up[x - 2]);
                }
            }
            int32_t diff = (int32_t)val - pred;
            if (diff >= half) diff -= range;
            else if (diff < -half) diff += range;

            uint32_t u = zigzag_encode(diff);
            unsigned k = rice_k(acc, cnt);
            uint32_t q = u >> k;
            if (q < BL_ESCAPE_LIMIT) {
                if (q > 0) bw_put(&w, (1U << q) - 1U, q);
                bw_put(&w, 0, 1);
                if (k > 0) bw_put(&w, u & ((1U << k) - 1U), k);
            } else {
                bw_put(&w, (1U << BL_ESCAPE_LIMIT) - 1U, BL_ESCAPE_LIMIT);
                bw_put(&w, val, t->sample_bits);
            }
            acc += u;
            cnt++;
            if (cnt >= 64) { acc >>= 1; cnt >>= 1; }
            if (w.overflow) { free(prev_row); free(curr_row); t->status = GPR_BL_BUFFER_TOO_SMALL; return NULL; }
        }
        if (t->lut) {
            uint16_t *tmp = prev_row; prev_row = curr_row; curr_row = tmp;
            has_prev = 1;
        }
    }
    free(prev_row); free(curr_row);
    bw_finish(&w);
    if (w.overflow) { t->status = GPR_BL_BUFFER_TOO_SMALL; return NULL; }
    t->size = w.pos;
    t->status = GPR_BL_OK;
    return NULL;
}

static void *decode_plane_worker(void *arg) {
    plane_task *t = (plane_task *)arg;
    const uint32_t mask = (t->sample_bits == 16) ? 0xFFFFU : ((1U << t->sample_bits) - 1U);
    const int32_t half = (int32_t)(1U << (t->sample_bits - 1));
    const int32_t range = (int32_t)(1U << t->sample_bits);
    const uint32_t y0 = (t->phase >> 1) & 1U;
    const uint32_t x0 = t->phase & 1U;
    const uint32_t pw = (t->width - x0 + 1U) / 2U;

    uint16_t *prev_row = t->lut ? (uint16_t *)malloc(pw * sizeof(uint16_t)) : NULL;
    uint16_t *curr_row = t->lut ? (uint16_t *)malloc(pw * sizeof(uint16_t)) : NULL;
    if (t->lut && (!prev_row || !curr_row)) {
        free(prev_row); free(curr_row);
        t->status = GPR_BL_NOMEM;
        return NULL;
    }

    bl_reader r = { t->in_buf, t->size, 0, 0, 0, 0 };
    uint32_t acc = 32, cnt = 1;
    int has_prev = 0;

    for (uint32_t y = y0; y < t->height; y += 2) {
        uint16_t *row = t->dst + (size_t)y * t->width;
        const uint16_t *row_up = (y >= 2) ? (t->dst + (size_t)(y - 2) * t->width) : NULL;
        uint32_t px = 0;
        for (uint32_t x = x0; x < t->width; x += 2, ++px) {
            int32_t pred;
            if (t->lut) {
                if (!has_prev) {
                    pred = (px > 0) ? (int32_t)curr_row[px - 1] : 0;
                } else if (px == 0) {
                    pred = (int32_t)prev_row[0];
                } else {
                    pred = med_predict((int32_t)curr_row[px - 1], (int32_t)prev_row[px], (int32_t)prev_row[px - 1]);
                }
            } else {
                if (!row_up) {
                    pred = (x >= 2) ? (int32_t)row[x - 2] : 0;
                } else if (x < 2) {
                    pred = (int32_t)row_up[x];
                } else {
                    pred = med_predict((int32_t)row[x - 2], (int32_t)row_up[x], (int32_t)row_up[x - 2]);
                }
            }
            unsigned k = rice_k(acc, cnt);
            uint32_t q = br_unary_ones(&r);
            uint32_t val, u;
            if (q < BL_ESCAPE_LIMIT) {
                uint32_t rem = br_get(&r, k);
                u = (q << k) | rem;
                int32_t diff = zigzag_decode(u);
                val = (uint32_t)(pred + diff) & mask;
            } else {
                val = br_get(&r, t->sample_bits);
                int32_t diff = (int32_t)val - pred;
                if (diff >= half) diff -= range;
                else if (diff < -half) diff += range;
                u = zigzag_encode(diff);
            }
            if (r.underflow) { free(prev_row); free(curr_row); t->status = GPR_BL_CORRUPT; return NULL; }
            if (t->lut) {
                curr_row[px] = (uint16_t)val;
                row[x] = t->lut[val];
            } else {
                row[x] = (uint16_t)val;
            }
            acc += u;
            cnt++;
            if (cnt >= 64) { acc >>= 1; cnt >>= 1; }
        }
        if (t->lut) {
            uint16_t *tmp = prev_row; prev_row = curr_row; curr_row = tmp;
            has_prev = 1;
        }
    }
    free(prev_row); free(curr_row);
    if (r.pos != r.size || r.nbits >= 8) { t->status = GPR_BL_CORRUPT; return NULL; }
    if (r.nbits > 0 && (r.bitbuf & ((1ULL << r.nbits) - 1ULL)) != 0) {
        t->status = GPR_BL_CORRUPT;
        return NULL;
    }
    t->status = GPR_BL_OK;
    return NULL;
}

static int encode_parallel_planes(const uint16_t *pixels, uint32_t width, uint32_t height,
                                  uint32_t input_bits, uint32_t sample_bits, const uint16_t *fwd_lut,
                                  uint32_t crc, uint8_t *out, size_t out_capacity, size_t *out_size) {
    if (out_capacity < BL_PARALLEL_HEADER_BYTES + 16)
        return GPR_BL_BUFFER_TOO_SMALL;
    uint64_t plane_pixels = ((uint64_t)(width + 1) / 2) * ((uint64_t)(height + 1) / 2);
    size_t plane_cap = (size_t)((plane_pixels * (BL_ESCAPE_LIMIT + sample_bits) + 64) / 8) + 16;

    plane_task tasks[4];
    memset(tasks, 0, sizeof(tasks));
    for (unsigned p = 0; p < 4; ++p) {
        tasks[p].src = pixels;
        tasks[p].lut = fwd_lut;
        tasks[p].width = width;
        tasks[p].height = height;
        tasks[p].input_bits = input_bits;
        tasks[p].sample_bits = sample_bits;
        tasks[p].phase = p;
        tasks[p].cap = plane_cap;
        tasks[p].buf = (uint8_t *)malloc(plane_cap);
        if (!tasks[p].buf) {
            for (unsigned j = 0; j < p; ++j) free(tasks[j].buf);
            return GPR_BL_NOMEM;
        }
    }

#if defined(GPR_BL_PTHREADS)
    pthread_t threads[3];
    int started[3] = {0, 0, 0};
    for (unsigned p = 1; p < 4; ++p) {
        started[p - 1] = (pthread_create(&threads[p - 1], NULL, encode_plane_worker, &tasks[p]) == 0);
        if (!started[p - 1]) encode_plane_worker(&tasks[p]);
    }
    encode_plane_worker(&tasks[0]);
    for (unsigned p = 1; p < 4; ++p) {
        if (started[p - 1]) pthread_join(threads[p - 1], NULL);
    }
#else
    for (unsigned p = 0; p < 4; ++p) encode_plane_worker(&tasks[p]);
#endif

    int rc = GPR_BL_OK;
    size_t total = BL_PARALLEL_HEADER_BYTES;
    for (unsigned p = 0; p < 4; ++p) {
        if (tasks[p].status != GPR_BL_OK) { rc = tasks[p].status; break; }
        if (tasks[p].size > UINT32_MAX || tasks[p].size > out_capacity - total) {
            rc = GPR_BL_BUFFER_TOO_SMALL;
            break;
        }
        total += tasks[p].size;
    }

    if (rc == GPR_BL_OK) {
        memcpy(out, GPR_BAYER_LOSSLESS_MAGIC, 4);
        put_u32_le(out + 4, width);
        put_u32_le(out + 8, height);
        put_u32_le(out + 12, sample_bits);
        put_u32_le(out + 16, BL_FLAG_PARALLEL_PLANES);
        put_u32_le(out + 20, crc);
        size_t pos = BL_PARALLEL_HEADER_BYTES;
        for (unsigned p = 0; p < 4; ++p) {
            put_u32_le(out + 24 + p * 4, (uint32_t)tasks[p].size);
            memcpy(out + pos, tasks[p].buf, tasks[p].size);
            pos += tasks[p].size;
        }
        *out_size = pos;
    }
    for (unsigned p = 0; p < 4; ++p) free(tasks[p].buf);
    return rc;
}

int gpr_bayer_lossless_encode_lut(const uint16_t *pixels, uint32_t width, uint32_t height,
                                  uint32_t input_bits, uint32_t out_sample_bits,
                                  const uint16_t *fwd_lut, uint8_t *out, size_t out_capacity,
                                  size_t *out_size) {
    if (!pixels || !out || !out_size || !valid_dims(width, height, out_sample_bits) ||
        (input_bits != 12 && input_bits != 14 && input_bits != 16))
        return GPR_BL_BAD_ARG;
    if (out_capacity < GPR_BAYER_LOSSLESS_HEADER_BYTES + 8)
        return GPR_BL_BUFFER_TOO_SMALL;

    if (fwd_lut) {
        /* Fused LUT always uses parallel 4-plane path (works for all valid w,h >= 2). */
        return encode_parallel_planes(pixels, width, height, input_bits, out_sample_bits, fwd_lut,
                                      0U, out, out_capacity, out_size);
    }

    uint32_t crc = gpr_gvid_crc32(0, pixels, (size_t)width * (size_t)height * sizeof(uint16_t));
    if (width >= 64 && height >= 64) {
        return encode_parallel_planes(pixels, width, height, input_bits, out_sample_bits, NULL,
                                      crc, out, out_capacity, out_size);
    }
    return GPR_BL_BAD_ARG; /* handled below in gpr_bayer_lossless_encode */
}

int gpr_bayer_lossless_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                              uint32_t sample_bits, uint8_t *out, size_t out_capacity,
                              size_t *out_size) {
    if (!pixels || !out || !out_size || !valid_dims(width, height, sample_bits))
        return GPR_BL_BAD_ARG;
    if (out_capacity < GPR_BAYER_LOSSLESS_HEADER_BYTES + 8)
        return GPR_BL_BUFFER_TOO_SMALL;

    uint32_t crc = gpr_gvid_crc32(0, pixels, (size_t)width * (size_t)height * sizeof(uint16_t));
    if (width >= 64 && height >= 64) {
        return encode_parallel_planes(pixels, width, height, sample_bits, sample_bits, NULL,
                                      crc, out, out_capacity, out_size);
    }

    const uint32_t mask = (sample_bits == 16) ? 0xFFFFU : ((1U << sample_bits) - 1U);
    const int32_t half = (int32_t)(1U << (sample_bits - 1));
    const int32_t range = (int32_t)(1U << sample_bits);

    memcpy(out, GPR_BAYER_LOSSLESS_MAGIC, 4);
    put_u32_le(out + 4, width);
    put_u32_le(out + 8, height);
    put_u32_le(out + 12, sample_bits);
    put_u32_le(out + 16, BL_FLAG_SERIAL);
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
            if (cnt[ph] >= 64) { acc[ph] >>= 1; cnt[ph] >>= 1; }
            if (w.overflow) return GPR_BL_BUFFER_TOO_SMALL;
        }
    }

    bw_finish(&w);
    if (w.overflow) return GPR_BL_BUFFER_TOO_SMALL;
    *out_size = GPR_BAYER_LOSSLESS_HEADER_BYTES + w.pos;
    return GPR_BL_OK;
}

int gpr_bayer_lossless_decode_lut(const uint8_t *in, size_t in_size,
                                  uint16_t *out_pixels, uint32_t expected_width,
                                  uint32_t expected_height, uint32_t expected_sample_bits,
                                  const uint16_t *inv_lut) {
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

    if ((flags != BL_FLAG_SERIAL && flags != BL_FLAG_PARALLEL_PLANES) ||
        !valid_dims(width, height, sample_bits))
        return GPR_BL_CORRUPT;
    if (width != expected_width || height != expected_height || sample_bits != expected_sample_bits)
        return GPR_BL_CORRUPT;

    if (flags == BL_FLAG_PARALLEL_PLANES) {
        if (in_size < BL_PARALLEL_HEADER_BYTES) return GPR_BL_CORRUPT;
        plane_task tasks[4];
        memset(tasks, 0, sizeof(tasks));
        size_t pos = BL_PARALLEL_HEADER_BYTES;
        for (unsigned p = 0; p < 4; ++p) {
            uint32_t psz = get_u32_le(in + 24 + p * 4);
            if (psz == 0 || (size_t)psz > in_size - pos) return GPR_BL_CORRUPT;
            tasks[p].dst = out_pixels;
            tasks[p].lut = inv_lut;
            tasks[p].width = width;
            tasks[p].height = height;
            tasks[p].sample_bits = sample_bits;
            tasks[p].phase = p;
            tasks[p].in_buf = in + pos;
            tasks[p].size = psz;
            pos += psz;
        }
        if (pos != in_size) return GPR_BL_CORRUPT;

#if defined(GPR_BL_PTHREADS)
        pthread_t threads[3];
        int started[3] = {0, 0, 0};
        for (unsigned p = 1; p < 4; ++p) {
            started[p - 1] = (pthread_create(&threads[p - 1], NULL, decode_plane_worker, &tasks[p]) == 0);
            if (!started[p - 1]) decode_plane_worker(&tasks[p]);
        }
        decode_plane_worker(&tasks[0]);
        for (unsigned p = 1; p < 4; ++p) {
            if (started[p - 1]) pthread_join(threads[p - 1], NULL);
        }
#else
        for (unsigned p = 0; p < 4; ++p) decode_plane_worker(&tasks[p]);
#endif
        for (unsigned p = 0; p < 4; ++p) {
            if (tasks[p].status != GPR_BL_OK) return tasks[p].status;
        }
        if (inv_lut) return GPR_BL_OK;
        uint32_t actual_crc = gpr_gvid_crc32(0, out_pixels, (size_t)width * (size_t)height * sizeof(uint16_t));
        return (actual_crc == expected_crc) ? GPR_BL_OK : GPR_BL_CORRUPT;
    }

    if (inv_lut) return GPR_BL_CORRUPT;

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
            if (cnt[ph] >= 64) { acc[ph] >>= 1; cnt[ph] >>= 1; }
        }
    }

    if (r.pos != r.size || r.nbits >= 8)
        return GPR_BL_CORRUPT;
    if (r.nbits > 0 && (r.bitbuf & ((1ULL << r.nbits) - 1ULL)) != 0)
        return GPR_BL_CORRUPT;

    uint32_t actual_crc = gpr_gvid_crc32(0, out_pixels, (size_t)width * (size_t)height * sizeof(uint16_t));
    if (actual_crc != expected_crc)
        return GPR_BL_CORRUPT;
    return GPR_BL_OK;
}

int gpr_bayer_lossless_decode(const uint8_t *in, size_t in_size,
                              uint16_t *out_pixels, uint32_t expected_width,
                              uint32_t expected_height, uint32_t expected_sample_bits) {
    return gpr_bayer_lossless_decode_lut(in, in_size, out_pixels, expected_width,
                                         expected_height, expected_sample_bits, NULL);
}
