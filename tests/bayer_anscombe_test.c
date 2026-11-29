/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_bayer_anscombe.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static void test_domain(uint32_t w, uint32_t h, uint32_t bits) {
    size_t n = (size_t)w * (size_t)h;
    uint16_t *src = (uint16_t *)malloc(n * sizeof(uint16_t));
    uint16_t *dst = (uint16_t *)malloc(n * sizeof(uint16_t));
    size_t cap = gpr_bayer_anscombe_max_bytes(w, h, bits);
    uint8_t *coded = (uint8_t *)malloc(cap);
    size_t coded_size = 0;
    gpr_anscombe_params p;
    gpr_anscombe_default_params(bits, &p);
    REQUIRE(src && dst && coded && cap > 0);

    uint32_t max_val = (bits == 16) ? 65535U : ((1U << bits) - 1U);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t v = (uint32_t)(((uint64_t)(x + y) * max_val) / (w + h));
            src[(size_t)y * w + x] = (uint16_t)v;
        }
    }

    REQUIRE(gpr_bayer_anscombe_encode(src, w, h, bits, &p, coded, cap, &coded_size) == GPR_AN_OK);
    REQUIRE(coded_size > GPR_BAYER_ANSCOMBE_HEADER_BYTES && coded_size <= cap);
    REQUIRE(gpr_bayer_anscombe_decode(coded, coded_size, dst, w, h, bits) == GPR_AN_OK);

    /* Verify every pixel error is bounded by physical quantization step (no blow-up, tiny bias). */
    double sum_err = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double y = (double)src[i] - (double)p.black_level;
        double sigma = (y > 0.0) ? sqrt((double)p.gain_alpha * y + (double)p.read_sigma * p.read_sigma)
                                 : (double)p.read_sigma;
        double err = (double)dst[i] - (double)src[i];
        sum_err += err;
        REQUIRE(fabs(err) <= 1.2 * p.step_sigma * sigma + 2.0);
    }
    double mean_bias = fabs(sum_err / (double)n);
    REQUIRE(mean_bias < p.read_sigma);

    /* Header corruption and truncation must be rejected. */
    coded[10] ^= 0x01;
    REQUIRE(gpr_bayer_anscombe_decode(coded, coded_size, dst, w, h, bits) == GPR_AN_CORRUPT);
    coded[10] ^= 0x01;
    REQUIRE(gpr_bayer_anscombe_decode(coded, GPR_BAYER_ANSCOMBE_HEADER_BYTES, dst, w, h, bits) == GPR_AN_CORRUPT);

    free(src); free(dst); free(coded);
}

int main(void) {
    test_domain(128, 96, 12);
    test_domain(128, 96, 14);
    test_domain(256, 192, 16);
    puts("PASS: bayer_anscombe AN01 roundtrip, sigma-bounded error, near-zero bias, and corruption checks");
    return 0;
}
