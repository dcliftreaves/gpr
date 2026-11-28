/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_bayer_lossless.h"
#include "gpr_gvid.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static void roundtrip_case(uint32_t w, uint32_t h, uint32_t bits, int pattern) {
    size_t n = (size_t)w * (size_t)h;
    uint16_t *src = (uint16_t *)malloc(n * sizeof(uint16_t));
    uint16_t *dst = (uint16_t *)malloc(n * sizeof(uint16_t));
    size_t max_bytes = gpr_bayer_lossless_max_bytes(w, h, bits);
    uint8_t *coded = (uint8_t *)malloc(max_bytes);
    size_t coded_size = 0;
    uint32_t mask = (bits == 16) ? 0xFFFFU : ((1U << bits) - 1U);
    REQUIRE(src && dst && coded && max_bytes > 0);

    uint32_t rng = 0x12345678U ^ (w * 31U + h * 17U + bits);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t v;
            if (pattern == 0) {
                /* Smooth Bayer gradient + per-phase offset */
                uint32_t phase_off = ((y & 1U) * 2U + (x & 1U)) * 200U;
                v = ((x * 5U + y * 3U + phase_off) & mask);
            } else if (pattern == 1) {
                /* Extreme 0 / max wraparound edges */
                v = ((x ^ y) & 2U) ? mask : 0U;
            } else {
                /* Full-range high-entropy pseudo-random noise (forces escape codes) */
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                v = rng & mask;
            }
            src[(size_t)y * w + x] = (uint16_t)v;
        }
    }

    REQUIRE(gpr_bayer_lossless_encode(src, w, h, bits, coded, max_bytes, &coded_size) == GPR_BL_OK);
    REQUIRE(coded_size > GPR_BAYER_LOSSLESS_HEADER_BYTES && coded_size <= max_bytes);
    memset(dst, 0xAA, n * sizeof(uint16_t));
    REQUIRE(gpr_bayer_lossless_decode(coded, coded_size, dst, w, h, bits) == GPR_BL_OK);
    REQUIRE(memcmp(src, dst, n * sizeof(uint16_t)) == 0);

    /* Bit flip must fail CRC verification */
    coded[coded_size - 1] ^= 0x01;
    REQUIRE(gpr_bayer_lossless_decode(coded, coded_size, dst, w, h, bits) == GPR_BL_CORRUPT);
    coded[coded_size - 1] ^= 0x01;

    /* Truncation must fail */
    REQUIRE(gpr_bayer_lossless_decode(coded, coded_size / 2, dst, w, h, bits) == GPR_BL_CORRUPT);
    /* Wrong geometry must fail */
    REQUIRE(gpr_bayer_lossless_decode(coded, coded_size, dst, w + 2, h, bits) == GPR_BL_CORRUPT);

    free(src); free(dst); free(coded);
}

int main(void) {
    const uint32_t bit_depths[3] = {12, 14, 16};
    const uint32_t dims[4][2] = {{2, 2}, {3, 3}, {128, 98}, {256, 192}};
    for (int b = 0; b < 3; ++b) {
        for (int d = 0; d < 4; ++d) {
            for (int p = 0; p < 3; ++p) {
                roundtrip_case(dims[d][0], dims[d][1], bit_depths[b], p);
            }
        }
    }
    /* Out-of-range sample for 12-bit must be rejected */
    uint16_t bad[4] = {0, 4096, 0, 0};
    uint8_t buf[128];
    size_t sz = 0;
    REQUIRE(gpr_bayer_lossless_encode(bad, 2, 2, 12, buf, sizeof(buf), &sz) == GPR_BL_BAD_ARG);
    puts("PASS: bayer_lossless bit-exact roundtrip across 12/14/16-bit, edges, wrap, noise, and corruption");
    return 0;
}
