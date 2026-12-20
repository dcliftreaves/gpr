/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_bayer_anscombe.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

/* Deterministic SplitMix64 + Irwin-Hall approximate unit Gaussian for repeatable C tests. */
static uint64_t rng_state = 0x475052414E3032ULL;
static uint64_t next_u64(void) {
    uint64_t z = (rng_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
static double next_gauss(void) {
    uint64_t z = next_u64();
    int32_t sum = 0;
    for (int i = 0; i < 6; ++i) sum += (int32_t)((z >> (i * 10)) & 1023ULL);
    return (double)(sum - 3069) / 724.0773439350247;
}

static void test_domain_and_odd_subbands(uint32_t w, uint32_t h, uint32_t bits) {
    size_t n = (size_t)w * (size_t)h;
    uint16_t *src = (uint16_t *)malloc(n * sizeof(uint16_t));
    uint16_t *dst = (uint16_t *)malloc(n * sizeof(uint16_t));
    size_t cap = gpr_bayer_an02_max_bytes(w, h, bits);
    uint8_t *coded = (uint8_t *)malloc(cap);
    size_t coded_size = 0;
    gpr_anscombe_params p;
    gpr_anscombe_default_params(bits, &p);
    REQUIRE(src && dst && coded && cap > 0);

    uint32_t max_val = (bits == 16) ? 65535U : ((1U << bits) - 1U);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t v = (uint32_t)(p.black_level + (((uint64_t)(x + y) * (p.white_level - p.black_level)) / (w + h)));
            if (v > max_val) v = max_val;
            src[(size_t)y * w + x] = (uint16_t)v;
        }
    }

    REQUIRE(gpr_bayer_an02_encode(src, w, h, bits, &p, coded, cap, &coded_size) == GPR_AN_OK);
    REQUIRE(coded_size > GPR_BAYER_AN02_HEADER_BYTES && coded_size <= cap);
    REQUIRE(gpr_bayer_an02_decode(coded, coded_size, dst, w, h, bits) == GPR_AN_OK);

    double sum_err = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double err = (double)dst[i] - (double)src[i];
        sum_err += err;
        double y = (double)src[i] - (double)p.black_level;
        double sigma = (y > 0.0) ? sqrt((double)p.gain_alpha * y + (double)p.read_sigma * p.read_sigma)
                                 : (double)p.read_sigma;
        if (fabs(err) > 3.5 * sigma + 4.0) { fprintf(stderr, "bad px i=%zu (%u,%u of %ux%u %ub): src=%u dst=%u err=%+.1f sigma=%.2f\n", i, (unsigned)(i%w), (unsigned)(i/w), w, h, bits, src[i], dst[i], err, sigma); exit(1); }
    }
    REQUIRE(fabs(sum_err / (double)n) < p.read_sigma + 1.0);

    /* Header bit-flip, payload bit-flip, and truncation must all return GPR_AN_CORRUPT. */
    coded[12] ^= 0x01;
    REQUIRE(gpr_bayer_an02_decode(coded, coded_size, dst, w, h, bits) == GPR_AN_CORRUPT);
    coded[12] ^= 0x01;

    coded[GPR_BAYER_AN02_HEADER_BYTES + (coded_size - GPR_BAYER_AN02_HEADER_BYTES) / 2] ^= 0x04;
    REQUIRE(gpr_bayer_an02_decode(coded, coded_size, dst, w, h, bits) == GPR_AN_CORRUPT);
    coded[GPR_BAYER_AN02_HEADER_BYTES + (coded_size - GPR_BAYER_AN02_HEADER_BYTES) / 2] ^= 0x04;

    REQUIRE(gpr_bayer_an02_decode(coded, coded_size - 1, dst, w, h, bits) == GPR_AN_CORRUPT);

    free(src); free(dst); free(coded);
}

static void test_photon_noise_compression_and_unbiased_denoise(void) {
    /* 508x380 has pw=254, ph=190 -> level-1 odd pw1=127, ph1=95 (mirrors IMX477 2028x1520 -> 1014 -> 507!) */
    const uint32_t w = 508, h = 380, bits = 12;
    const size_t n = (size_t)w * h;
    uint16_t *clean = (uint16_t *)malloc(n * sizeof(uint16_t));
    uint16_t *noisy = (uint16_t *)malloc(n * sizeof(uint16_t));
    uint16_t *rec02 = (uint16_t *)malloc(n * sizeof(uint16_t));
    size_t cap01 = gpr_bayer_anscombe_max_bytes(w, h, bits);
    size_t cap02 = gpr_bayer_an02_max_bytes(w, h, bits);
    uint8_t *buf01 = (uint8_t *)malloc(cap01);
    uint8_t *buf02 = (uint8_t *)malloc(cap02);
    REQUIRE(clean && noisy && rec02 && buf01 && buf02);

    /* IMX477 2x2 binned ISO 800 (gain = 8x) measured noise parameters */
    gpr_anscombe_params p = { 256, 4095, 0.7576f, 2.90f, 0.50f };

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            /* Smooth background sky/wall gradient + sharp bright cinema slate rectangle */
            double sig = 120.0 + 1600.0 * ((double)x / (double)w) * (0.4 + 0.6 * ((double)y / (double)h));
            if (x >= 160 && x < 340 && y >= 100 && y < 270) {
                sig = ((x & 1U) == (y & 1U)) ? 2400.0 : 1850.0; /* CFA chroma difference inside object */
            }
            double mu = (double)p.black_level + sig;
            clean[(size_t)y * w + x] = (uint16_t)llround(mu);

            double std_y = sqrt((double)p.gain_alpha * sig + (double)p.read_sigma * (double)p.read_sigma);
            long long sample = llround(mu + next_gauss() * std_y);
            if (sample < 0) sample = 0;
            if (sample > 4095) sample = 4095;
            noisy[(size_t)y * w + x] = (uint16_t)sample;
        }
    }

    size_t sz01 = 0, sz02 = 0;
    REQUIRE(gpr_bayer_anscombe_encode(noisy, w, h, bits, &p, buf01, cap01, &sz01) == GPR_AN_OK);
    REQUIRE(gpr_bayer_an02_encode(noisy, w, h, bits, &p, buf02, cap02, &sz02) == GPR_AN_OK);
    REQUIRE(gpr_bayer_an02_decode(buf02, sz02, rec02, w, h, bits) == GPR_AN_OK);

    double bps01 = (8.0 * (double)sz01) / (double)n;
    double bps02 = (8.0 * (double)sz02) / (double)n;

    double sum_bias = 0.0, mse_noisy = 0.0, mse_an02 = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double dn = (double)noisy[i] - (double)clean[i];
        double d2 = (double)rec02[i] - (double)clean[i];
        sum_bias += d2;
        mse_noisy += dn * dn;
        mse_an02  += d2 * d2;
    }
    double mean_bias = sum_bias / (double)n;
    mse_noisy /= (double)n;
    mse_an02  /= (double)n;

    printf("AN02 benchmark (%ux%u 12-bit ISO800): AN01=%.3f bps -> AN02=%.3f bps (%.2fx smaller than AN01, %.2fx vs 12b RAW), "
           "bias=%+.4f ADU, RMSE_noisy=%.2f -> RMSE_AN02=%.2f ADU\n",
           w, h, bps01, bps02, bps01 / bps02, 12.0 / bps02,
           mean_bias, sqrt(mse_noisy), sqrt(mse_an02));

    /* AN02 must compress substantially smaller than AN01 (< 2.2 bps), remain unbiased (< 0.5 ADU),
     * and reconstruct closer to clean ground truth than the raw noisy frame! */
    REQUIRE(bps02 < 2.20 && bps02 < bps01 * 0.65);
    REQUIRE(fabs(mean_bias) < 0.50);
    REQUIRE(mse_an02 < mse_noisy);

    free(clean); free(noisy); free(rec02); free(buf01); free(buf02);
}

static void test_an03_star_tetrix_all_cfa_and_corruption(void) {
    const uint32_t w = 130, h = 98, bits = 12;
    const size_t n = (size_t)w * h;
    uint16_t *src = (uint16_t *)malloc(n * sizeof(uint16_t));
    uint16_t *dst = (uint16_t *)malloc(n * sizeof(uint16_t));
    size_t cap = gpr_bayer_an03_max_bytes(w, h, bits);
    uint8_t *coded = (uint8_t *)malloc(cap);
    REQUIRE(src && dst && coded);

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t base = 320U + (uint32_t)((y * 2200ULL) / h) + (uint32_t)((x * 900ULL) / w);
            uint32_t tint = (((y & 1U) == 0U && (x & 1U) == 0U) ? 80U : 0U);
            src[(size_t)y * w + x] = (uint16_t)((base + tint) & 4095U);
        }
    }

    gpr_anscombe_params p;
    gpr_anscombe_default_params(bits, &p);
    p.step_sigma = 0.75f;

    for (uint32_t cfa = 0; cfa < 4U; ++cfa) {
        size_t sz = 0;
        REQUIRE(gpr_bayer_an03_encode(src, w, h, bits, cfa, &p, coded, cap, &sz) == GPR_AN_OK);
        REQUIRE(sz > GPR_BAYER_AN03_HEADER_BYTES && memcmp(coded, GPR_BAYER_AN03_MAGIC, 4) == 0);
        REQUIRE(coded[4] == 1U); /* v1 bit-exact when CAQ_OFF */
        REQUIRE(gpr_bayer_an03_decode(coded, sz, dst, w, h, bits) == GPR_AN_OK);
        double mse = 0.0;
        for (size_t i = 0; i < n; ++i) {
            double d = (double)dst[i] - (double)src[i];
            mse += d * d;
        }
        double rmse = sqrt(mse / (double)n);
        REQUIRE(rmse < 12.0);
        /* Verify CRC corruption rejection */
        coded[sz - 1] ^= 0x55U;
        REQUIRE(gpr_bayer_an03_decode(coded, sz, dst, w, h, bits) == GPR_AN_CORRUPT);
        coded[sz - 1] ^= 0x55U;
        REQUIRE(gpr_bayer_an03_decode(coded, sz - 1, dst, w, h, bits) == GPR_AN_CORRUPT);

        /* Verify CAQ_MEDIUM and CAQ_HIGH (quarter-res 4:2:0-style chroma) */
        size_t sz_med = 0, sz_high = 0;
        REQUIRE(gpr_bayer_an03_encode_ex(src, w, h, bits, cfa, GPR_AN03_CAQ_MEDIUM, &p, coded, cap, &sz_med, 0) == GPR_AN_OK);
        REQUIRE(coded[4] == 2U && ((coded[7] >> 2) & 3U) == GPR_AN03_CAQ_MEDIUM);
        REQUIRE(gpr_bayer_an03_decode(coded, sz_med, dst, w, h, bits) == GPR_AN_OK);

        REQUIRE(gpr_bayer_an03_encode_ex(src, w, h, bits, cfa, GPR_AN03_CAQ_HIGH, &p, coded, cap, &sz_high, 1) == GPR_AN_OK);
        REQUIRE(coded[4] == 2U && ((coded[7] >> 2) & 3U) == GPR_AN03_CAQ_HIGH);
        REQUIRE(sz_high <= sz);
        REQUIRE(gpr_bayer_an03_decode(coded, sz_high, dst, w, h, bits) == GPR_AN_OK);
        double mse_h = 0.0;
        for (size_t i = 0; i < n; ++i) {
            double d = (double)dst[i] - (double)src[i];
            mse_h += d * d;
        }
        REQUIRE(sqrt(mse_h / (double)n) < 15.0);
        /* Invalid CAQ mode rejected */
        REQUIRE(gpr_bayer_an03_encode_ex(src, w, h, bits, cfa, 3U, &p, coded, cap, &sz_high, 0) == GPR_AN_BAD_ARG);
    }

    free(src); free(dst); free(coded);
}

int main(void) {
    test_domain_and_odd_subbands(16, 12, 12);     /* tiny 1-level / 2-level geometry */
    test_domain_and_odd_subbands(130, 98, 12);    /* odd pw=65, ph=49 at level 1 */
    test_domain_and_odd_subbands(128, 96, 14);
    test_domain_and_odd_subbands(254, 190, 16);   /* odd 16-bit geometry */
    test_photon_noise_compression_and_unbiased_denoise();
    test_an03_star_tetrix_all_cfa_and_corruption();
    puts("PASS: bayer_an02 + bayer_an03 Star-Tetrix Quad compression, zero-bias Makitalo-Foi inverse, odd subbands, and corruption checks");
    return 0;
}
