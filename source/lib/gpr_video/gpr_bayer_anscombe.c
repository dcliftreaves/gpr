/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_bayer_anscombe.h"
#include "gpr_bayer_lossless.h"
#include "gpr_gvid.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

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

void gpr_anscombe_default_params(uint32_t sample_bits, gpr_anscombe_params *out) {
    if (!out) return;
    if (sample_bits == 12) {
        out->black_level = 256;
        out->white_level = 4095;
        out->gain_alpha = 1.0f;
        out->read_sigma = 1.5f;
        out->step_sigma = 0.5f;
    } else if (sample_bits == 14) {
        out->black_level = 1024;
        out->white_level = 16383;
        out->gain_alpha = 4.0f;
        out->read_sigma = 4.0f;
        out->step_sigma = 0.5f;
    } else {
        out->black_level = 4096;
        out->white_level = 62914;
        out->gain_alpha = 15.86f;
        out->read_sigma = 15.16f;
        out->step_sigma = 0.5f;
    }
}

size_t gpr_bayer_anscombe_max_bytes(uint32_t width, uint32_t height, uint32_t sample_bits) {
    size_t bl_max = gpr_bayer_lossless_max_bytes(width, height, sample_bits);
    return bl_max ? (GPR_BAYER_ANSCOMBE_HEADER_BYTES + bl_max) : 0;
}

static int32_t forward_anscombe_sample(uint32_t raw, const gpr_anscombe_params *p,
                                       double c_const, double z0) {
    double y = (double)raw - (double)p->black_level;
    double z;
    if (y >= 0.0) {
        z = (2.0 / (double)p->gain_alpha) * sqrt((double)p->gain_alpha * y + c_const);
    } else {
        z = z0 + y / (double)p->read_sigma;
    }
    return (int32_t)llround(z / (double)p->step_sigma);
}

static uint16_t inverse_anscombe_sample(int32_t q, const gpr_anscombe_params *p,
                                        double c_const, double z0, uint32_t max_val) {
    double z_hat = (double)q * (double)p->step_sigma;
    double y_hat;
    if (z_hat >= z0) {
        double half_az = 0.5 * (double)p->gain_alpha * z_hat;
        y_hat = (half_az * half_az - c_const) / (double)p->gain_alpha;
    } else {
        y_hat = (z_hat - z0) * (double)p->read_sigma;
    }
    long long rec = llround(y_hat + (double)p->black_level);
    if (rec < 0) rec = 0;
    if (rec > (long long)max_val) rec = (long long)max_val;
    return (uint16_t)rec;
}

int gpr_bayer_anscombe_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                              uint32_t sample_bits, const gpr_anscombe_params *params,
                              uint8_t *out, size_t out_capacity, size_t *out_size) {
    if (!pixels || !params || !out || !out_size)
        return GPR_AN_BAD_ARG;
    if ((sample_bits != 12 && sample_bits != 14 && sample_bits != 16) ||
        !params_valid(params, sample_bits))
        return GPR_AN_BAD_ARG;
    if (out_capacity <= GPR_BAYER_ANSCOMBE_HEADER_BYTES)
        return GPR_AN_BUFFER_TOO_SMALL;

    const uint32_t lut_len = (1U << sample_bits);
    const uint32_t max_val = lut_len - 1U;
    const double alpha = (double)params->gain_alpha;
    const double rsig = (double)params->read_sigma;
    const double c_const = 0.375 * alpha * alpha + rsig * rsig;
    const double z0 = (2.0 / alpha) * sqrt(c_const);

    int32_t q_min = forward_anscombe_sample(0, params, c_const, z0);
    int32_t q_max = forward_anscombe_sample(max_val, params, c_const, z0);
    if (q_max < q_min || (uint64_t)(q_max - q_min) > 65535ULL)
        return GPR_AN_BAD_ARG;

    uint32_t q_span = (uint32_t)(q_max - q_min);
    uint32_t q_bits = (q_span < 4096U) ? 12U : ((q_span < 16384U) ? 14U : 16U);

    uint16_t *fwd_lut = (uint16_t *)malloc(lut_len * sizeof(uint16_t));
    if (!fwd_lut) return GPR_AN_NOMEM;

    for (uint32_t v = 0; v < lut_len; ++v) {
        int32_t q = forward_anscombe_sample(v, params, c_const, z0);
        if (q < q_min) q = q_min;
        if (q > q_max) q = q_max;
        fwd_lut[v] = (uint16_t)(q - q_min);
    }

    size_t bl_size = 0;
    int bl_rc = gpr_bayer_lossless_encode_lut(
        pixels, width, height, sample_bits, q_bits, fwd_lut,
        out + GPR_BAYER_ANSCOMBE_HEADER_BYTES,
        out_capacity - GPR_BAYER_ANSCOMBE_HEADER_BYTES,
        &bl_size);
    free(fwd_lut);

    if (bl_rc == GPR_BL_BUFFER_TOO_SMALL) return GPR_AN_BUFFER_TOO_SMALL;
    if (bl_rc == GPR_BL_NOMEM) return GPR_AN_NOMEM;
    if (bl_rc != GPR_BL_OK) return GPR_AN_BAD_ARG;

    memcpy(out, GPR_BAYER_ANSCOMBE_MAGIC, 4);
    put_u32_le(out + 4, width);
    put_u32_le(out + 8, height);
    put_u32_le(out + 12, sample_bits);
    put_u32_le(out + 16, params->black_level);
    put_u32_le(out + 20, params->white_level);
    put_f32_le(out + 24, params->gain_alpha);
    put_f32_le(out + 28, params->read_sigma);
    put_f32_le(out + 32, params->step_sigma);
    put_u32_le(out + 36, (uint32_t)q_min);
    put_u32_le(out + 40, q_bits);
    put_u32_le(out + 44, gpr_gvid_crc32(0, out, 44));

    *out_size = GPR_BAYER_ANSCOMBE_HEADER_BYTES + bl_size;
    return GPR_AN_OK;
}

int gpr_bayer_anscombe_decode(const uint8_t *in, size_t in_size,
                              uint16_t *out_pixels, uint32_t expected_width,
                              uint32_t expected_height, uint32_t expected_sample_bits) {
    if (!in || !out_pixels)
        return GPR_AN_BAD_ARG;
    if (in_size <= GPR_BAYER_ANSCOMBE_HEADER_BYTES)
        return GPR_AN_CORRUPT;
    if (memcmp(in, GPR_BAYER_ANSCOMBE_MAGIC, 4) != 0)
        return GPR_AN_CORRUPT;
    if (get_u32_le(in + 44) != gpr_gvid_crc32(0, in, 44))
        return GPR_AN_CORRUPT;

    uint32_t width = get_u32_le(in + 4);
    uint32_t height = get_u32_le(in + 8);
    uint32_t sample_bits = get_u32_le(in + 12);
    gpr_anscombe_params p;
    p.black_level = get_u32_le(in + 16);
    p.white_level = get_u32_le(in + 20);
    p.gain_alpha = get_f32_le(in + 24);
    p.read_sigma = get_f32_le(in + 28);
    p.step_sigma = get_f32_le(in + 32);
    int32_t q_min = (int32_t)get_u32_le(in + 36);
    uint32_t q_bits = get_u32_le(in + 40);

    if (width != expected_width || height != expected_height || sample_bits != expected_sample_bits)
        return GPR_AN_CORRUPT;
    if ((q_bits != 12 && q_bits != 14 && q_bits != 16) || !params_valid(&p, sample_bits))
        return GPR_AN_CORRUPT;

    const uint32_t inv_len = (1U << q_bits);
    const uint32_t max_val = (sample_bits == 16) ? 65535U : ((1U << sample_bits) - 1U);
    const double alpha = (double)p.gain_alpha;
    const double rsig = (double)p.read_sigma;
    const double c_const = 0.375 * alpha * alpha + rsig * rsig;
    const double z0 = (2.0 / alpha) * sqrt(c_const);

    uint16_t *inv_lut = (uint16_t *)malloc(inv_len * sizeof(uint16_t));
    if (!inv_lut) return GPR_AN_NOMEM;
    for (uint32_t qi = 0; qi < inv_len; ++qi) {
        int32_t q = q_min + (int32_t)qi;
        inv_lut[qi] = inverse_anscombe_sample(q, &p, c_const, z0, max_val);
    }

    int bl_rc = gpr_bayer_lossless_decode_lut(
        in + GPR_BAYER_ANSCOMBE_HEADER_BYTES,
        in_size - GPR_BAYER_ANSCOMBE_HEADER_BYTES,
        out_pixels, width, height, q_bits, inv_lut);
    free(inv_lut);
    return (bl_rc == GPR_BL_OK) ? GPR_AN_OK : GPR_AN_CORRUPT;
}
