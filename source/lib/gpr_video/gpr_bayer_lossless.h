/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#ifndef GPR_BAYER_LOSSLESS_H
#define GPR_BAYER_LOSSLESS_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Bit-exact reversible Bayer lossless codec (GVID FourCC "BL01").
 * Uses JPEG-LS-style MED prediction on same-color CFA sites (x-2, y-2)
 * with per-phase adaptive Golomb-Rice entropy coding and bounded escape codes.
 * Zero external codec dependencies; 100% bit-exact across 12/14/16-bit Bayer.
 */
#define GPR_BAYER_LOSSLESS_MAGIC "BL01"
#define GPR_BAYER_LOSSLESS_HEADER_BYTES 24

enum {
    GPR_BL_OK = 0,
    GPR_BL_BAD_ARG = -1,
    GPR_BL_CORRUPT = -2,
    GPR_BL_NOMEM = -3,
    GPR_BL_BUFFER_TOO_SMALL = -4
};

/* Conservative upper bound on encoded output buffer size in bytes. */
size_t gpr_bayer_lossless_max_bytes(uint32_t width, uint32_t height, uint32_t sample_bits);

/* Encode tightly packed little-endian uint16_t Bayer samples into out[0..out_capacity].
 * On success returns GPR_BL_OK and writes actual byte count to *out_size. */
int gpr_bayer_lossless_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                              uint32_t sample_bits, uint8_t *out, size_t out_capacity,
                              size_t *out_size);

/* Fused LUT variant: applies fwd_lut[pixels[i]] in-place inside parallel plane workers
 * with zero intermediate frame buffer allocation (skips raw-CRC when fwd_lut != NULL
 * since the outer AN01 container owns its header+payload integrity). */
int gpr_bayer_lossless_encode_lut(const uint16_t *pixels, uint32_t width, uint32_t height,
                                  uint32_t input_bits, uint32_t out_sample_bits,
                                  const uint16_t *fwd_lut, uint8_t *out, size_t out_capacity,
                                  size_t *out_size);

/* Decode a BL01 payload back into tightly packed little-endian uint16_t Bayer samples.
 * Verifies header, bounds, and exact decoded raw CRC-32. */
int gpr_bayer_lossless_decode(const uint8_t *in, size_t in_size,
                              uint16_t *out_pixels, uint32_t expected_width,
                              uint32_t expected_height, uint32_t expected_sample_bits);

/* Fused inverse LUT variant: decodes and applies inv_lut[q] inside parallel plane workers
 * without a second full-frame memory pass. */
int gpr_bayer_lossless_decode_lut(const uint8_t *in, size_t in_size,
                                  uint16_t *out_pixels, uint32_t expected_width,
                                  uint32_t expected_height, uint32_t expected_sample_bits,
                                  const uint16_t *inv_lut);

#ifdef __cplusplus
}
#endif
#endif
