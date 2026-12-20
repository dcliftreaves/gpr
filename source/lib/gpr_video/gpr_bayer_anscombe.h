/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#ifndef GPR_BAYER_ANSCOMBE_H
#define GPR_BAYER_ANSCOMBE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Photon-noise-optimal variance-stabilized Bayer codec (GVID FourCC "AN01").
 *
 * Applies a Generalized Anscombe Transform calibrated to the sensor's measured
 * Poisson-Gaussian noise model: Var(y) = gain_alpha * y + read_sigma^2
 * (for ADU counts y above black_level), quantizes uniformly in constant-noise
 * sigma units (step_sigma, e.g. 0.50 -> <1% physical SNR penalty, zero bias),
 * and encodes the resulting integer mosaic with 4-thread parallel BL01
 * (same-color MED + adaptive Golomb-Rice).
 */
#define GPR_BAYER_ANSCOMBE_MAGIC "AN01"
#define GPR_BAYER_ANSCOMBE_HEADER_BYTES 48

enum {
    GPR_AN_OK = 0,
    GPR_AN_BAD_ARG = -1,
    GPR_AN_CORRUPT = -2,
    GPR_AN_NOMEM = -3,
    GPR_AN_BUFFER_TOO_SMALL = -4
};

typedef struct {
    uint32_t black_level;   /* Sensor black level in ADU */
    uint32_t white_level;   /* Sensor white level in ADU */
    float    gain_alpha;    /* Shot-noise gain in ADU / electron (> 0) */
    float    read_sigma;    /* Electronic read noise std in ADU (> 0) */
    float    step_sigma;    /* Quantization step in noise sigma units (e.g. 0.5f) */
} gpr_anscombe_params;

/* Populate sensible default noise parameters for a given sample_bits domain (12/14/16). */
void gpr_anscombe_default_params(uint32_t sample_bits, gpr_anscombe_params *out);

/* Conservative upper bound on encoded AN01 output size in bytes. */
size_t gpr_bayer_anscombe_max_bytes(uint32_t width, uint32_t height, uint32_t sample_bits);

/* Encode tightly packed little-endian uint16_t Bayer samples into AN01 format. */
int gpr_bayer_anscombe_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                              uint32_t sample_bits, const gpr_anscombe_params *params,
                              uint8_t *out, size_t out_capacity, size_t *out_size);

/* Decode an AN01 payload back into tightly packed little-endian uint16_t linear Bayer samples. */
int gpr_bayer_anscombe_decode(const uint8_t *in, size_t in_size,
                              uint16_t *out_pixels, uint32_t expected_width,
                              uint32_t expected_height, uint32_t expected_sample_bits);

/* Wavelet + Generalized Anscombe photon-calibrated Bayer codec (GVID FourCC "AN02").
 *
 * Combines the calibrated Generalized Anscombe variance-stabilizing transform with a
 * 4-thread parallel 3-level reversible 5/3 LeGall lifting wavelet, subband-noise-calibrated
 * dead-zone quantization, Zero-Run-Length + Adaptive Golomb-Rice entropy coding, and
 * Makitalo-Foi variance-compensated unbiased inverse Anscombe reconstruction (~1.3-1.9 bps).
 */
#define GPR_BAYER_AN02_MAGIC "AN02"
#define GPR_BAYER_AN02_HEADER_BYTES 64

size_t gpr_bayer_an02_max_bytes(uint32_t width, uint32_t height, uint32_t sample_bits);

int gpr_bayer_an02_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                          uint32_t sample_bits, const gpr_anscombe_params *params,
                          uint8_t *out, size_t out_capacity, size_t *out_size);

/* Single-threaded variant for frame-level multi-worker pipelines (zero internal thread spawning). */
int gpr_bayer_an02_encode_st(const uint16_t *pixels, uint32_t width, uint32_t height,
                             uint32_t sample_bits, const gpr_anscombe_params *params,
                             uint8_t *out, size_t out_capacity, size_t *out_size);

int gpr_bayer_an02_decode(const uint8_t *in, size_t in_size,
                          uint16_t *out_pixels, uint32_t expected_width,
                          uint32_t expected_height, uint32_t expected_sample_bits);

/* Next-gen Star-Tetrix 4:4:4 + 2x2 Quad-Coded Wavelet-Anscombe Bayer codec (GVID FourCC "AN03").
 *
 * Applies the Generalized Anscombe variance-stabilizing transform, reversible site-aligned
 * 4:4:4 green-average subtraction (GS, GD, RG_site, BG_site) with exact analytical noise-floor
 * scaling per plane, ARM NEON int16 3-level 5/3 LeGall lifting, and HTJ2K-style 2x2 quad
 * significance-mask + Golomb-Rice entropy coding.
 *
 * cfa_phase: 0=RGGB, 1=GBRG, 2=GRBG, 3=BGGR.
 */
#define GPR_BAYER_AN03_MAGIC "AN03"
#define GPR_BAYER_AN03_HEADER_BYTES 64

/* Component-Aware Quantization (CAQ) modes for AN03.
 * Preserves full-resolution Green Sum (GS / luma) while relaxing or dropping
 * high-frequency chroma (RG_site, BG_site) and green-difference (GD) subbands.
 *   OFF    (0): Standard 4:4:4 Star-Tetrix (~8-9:1 at 0.75 sigma, AN03 v1 bit-exact).
 *   MEDIUM (1): Gentle Lv0/Lv1 chroma relaxation (~10-12:1, AN03 v2).
 *   HIGH   (2): Quarter-res 4:2:0-style chroma (drops Lv0 chroma/GD subbands, ~13-17:1, faster).
 */
enum {
    GPR_AN03_CAQ_OFF    = 0,
    GPR_AN03_CAQ_MEDIUM = 1,
    GPR_AN03_CAQ_HIGH   = 2
};

size_t gpr_bayer_an03_max_bytes(uint32_t width, uint32_t height, uint32_t sample_bits);

int gpr_bayer_an03_encode(const uint16_t *pixels, uint32_t width, uint32_t height,
                          uint32_t sample_bits, uint32_t cfa_phase,
                          const gpr_anscombe_params *params,
                          uint8_t *out, size_t out_capacity, size_t *out_size);

/* Single-threaded variant for frame-level multi-worker pipelines (zero internal thread spawning). */
int gpr_bayer_an03_encode_st(const uint16_t *pixels, uint32_t width, uint32_t height,
                             uint32_t sample_bits, uint32_t cfa_phase,
                             const gpr_anscombe_params *params,
                             uint8_t *out, size_t out_capacity, size_t *out_size);

/* Extended AN03 encoder with explicit Component-Aware Quantization (caq_mode) and threading control. */
int gpr_bayer_an03_encode_ex(const uint16_t *pixels, uint32_t width, uint32_t height,
                             uint32_t sample_bits, uint32_t cfa_phase, uint32_t caq_mode,
                             const gpr_anscombe_params *params,
                             uint8_t *out, size_t out_capacity, size_t *out_size,
                             int single_thread);

int gpr_bayer_an03_decode(const uint8_t *in, size_t in_size,
                          uint16_t *out_pixels, uint32_t expected_width,
                          uint32_t expected_height, uint32_t expected_sample_bits);

#ifdef __cplusplus
}
#endif
#endif
