/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* High-throughput multithreaded GVID -> rgb48le cinema renderer & single-frame slice decoder.
 *
 * Features:
 * 1. Decodes all GVID v2/v3 codecs: VC-5, AN01 (Anscombe), AN02 (Wavelet-Anscombe), BL01 (Lossless).
 * 2. 4-thread same-color Bayer hot & dead/cold defect-pixel suppression (--dpc on|off, default on).
 * 3. DNG 1.4 OpcodeList2 GainMap 2D bilinear flat-field vignette & color-shading correction.
 * 4. 4-thread Hamilton-Adams edge-directed + (R-G)/(B-G) color-difference demosaicing
 *    (--demosaic ha|bilinear, default ha) eliminating edge zippering and false-color moire.
 * 5. Per-frame D50-PCS Bradford ColorMatrix1 + AsShotNeutral + gpr.look.v1 (exposure, ASC-CDL,
 *    highlight knee, Rec.709 OETF, midtone grain) -> streaming rgb48le stdout.
 */
#include "gpr_bayer_anscombe.h"
#include "gpr_bayer_lossless.h"
#include "gpr_gvid.h"
#include "gpr_gvid_reader.h"
#include "vc5_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace {

struct LookSpec {
    float exposure_ev = 0.0f;
    float slope[3] = {1.0f, 1.0f, 1.0f};
    float offset[3] = {0.0f, 0.0f, 0.0f};
    float power[3] = {1.0f, 1.0f, 1.0f};
    float saturation = 1.0f;
    float highlight_knee = 0.0f;
    float grain_sigma = 0.0f;
    uint64_t grain_seed = 0;
};

struct FrameCal {
    float black = 0.0f;
    float white = 4095.0f;
    float wb[3] = {1.0f, 1.0f, 1.0f};
    float m[9] = {1.0f, 0.0f, 0.0f,
                  0.0f, 1.0f, 0.0f,
                  0.0f, 0.0f, 1.0f};
};

struct GainMapGrid {
    uint32_t rows = 0;
    uint32_t cols = 0;
    std::vector<float> gains;
    bool active() const { return rows >= 2 && cols >= 2 && gains.size() == (size_t)rows * cols; }
};

struct GainMapSampler {
    GainMapGrid phase_grid[4];
    bool has_any = false;
    std::vector<uint32_t> x0[4], x1[4], y0[4], y1[4];
    std::vector<float> xf[4], yf[4];

    void prepare(uint32_t W, uint32_t H) {
        has_any = false;
        for (int p = 0; p < 4; ++p) {
            if (!phase_grid[p].active()) continue;
            has_any = true;
            uint32_t rows = phase_grid[p].rows;
            uint32_t cols = phase_grid[p].cols;
            x0[p].resize(W); x1[p].resize(W); xf[p].resize(W);
            y0[p].resize(H); y1[p].resize(H); yf[p].resize(H);
            for (uint32_t x = 0; x < W; ++x) {
                float u = (W > 1) ? ((float)x * (float)(cols - 1) / (float)(W - 1)) : 0.0f;
                uint32_t i0 = (uint32_t)u;
                if (i0 >= cols - 1) { i0 = cols - 2; u = (float)(cols - 1); }
                x0[p][x] = i0;
                x1[p][x] = i0 + 1;
                xf[p][x] = u - (float)i0;
            }
            for (uint32_t y = 0; y < H; ++y) {
                float v = (H > 1) ? ((float)y * (float)(rows - 1) / (float)(H - 1)) : 0.0f;
                uint32_t j0 = (uint32_t)v;
                if (j0 >= rows - 1) { j0 = rows - 2; v = (float)(rows - 1); }
                y0[p][y] = j0;
                y1[p][y] = j0 + 1;
                yf[p][y] = v - (float)j0;
            }
        }
    }

    inline float sample(int phase, uint32_t y, uint32_t x) const {
        const GainMapGrid &gm = phase_grid[phase];
        if (!gm.active()) return 1.0f;
        uint32_t r0 = y0[phase][y], r1 = y1[phase][y];
        uint32_t c0 = x0[phase][x], c1 = x1[phase][x];
        float fx = xf[phase][x], fy = yf[phase][y];
        const float *g = gm.gains.data();
        uint32_t cols = gm.cols;
        float top = g[(size_t)r0 * cols + c0] + fx * (g[(size_t)r0 * cols + c1] - g[(size_t)r0 * cols + c0]);
        float bot = g[(size_t)r1 * cols + c0] + fx * (g[(size_t)r1 * cols + c1] - g[(size_t)r1 * cols + c0]);
        return top + fy * (bot - top);
    }
};

static bool parse_spec_file(const char *path, LookSpec *look, std::vector<FrameCal> *frames,
                            GainMapSampler *shading) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    std::vector<char> line_buf(65536);
    while (std::fgets(line_buf.data(), (int)line_buf.size(), f)) {
        const char *line = line_buf.data();
        if (std::strncmp(line, "LOOK ", 5) == 0) {
            unsigned long long seed = 0;
            if (std::sscanf(line + 5, "%f %f %f %f %f %f %f %f %f %f %f %f %f %llu",
                            &look->exposure_ev,
                            &look->slope[0], &look->slope[1], &look->slope[2],
                            &look->offset[0], &look->offset[1], &look->offset[2],
                            &look->power[0], &look->power[1], &look->power[2],
                            &look->saturation, &look->highlight_knee,
                            &look->grain_sigma, &seed) >= 13) {
                look->grain_seed = (uint64_t)seed;
            }
        } else if (std::strncmp(line, "FRAME ", 6) == 0) {
            FrameCal fc{};
            if (std::sscanf(line + 6, "%f %f %f %f %f %f %f %f %f %f %f %f %f %f",
                            &fc.black, &fc.white,
                            &fc.wb[0], &fc.wb[1], &fc.wb[2],
                            &fc.m[0], &fc.m[1], &fc.m[2],
                            &fc.m[3], &fc.m[4], &fc.m[5],
                            &fc.m[6], &fc.m[7], &fc.m[8]) == 14) {
                frames->push_back(fc);
            }
        } else if (shading && std::strncmp(line, "GAINMAP ", 8) == 0) {
            const char *p = line + 8;
            char *end = nullptr;
            long phase = std::strtol(p, &end, 10); p = end;
            long rows = std::strtol(p, &end, 10);  p = end;
            long cols = std::strtol(p, &end, 10);  p = end;
            if (phase >= -1 && phase <= 3 && rows >= 2 && rows <= 256 && cols >= 2 && cols <= 256) {
                std::vector<float> vals;
                vals.reserve((size_t)(rows * cols));
                for (long k = 0; k < rows * cols; ++k) {
                    float gv = std::strtof(p, &end);
                    if (end == p) break;
                    vals.push_back(gv);
                    p = end;
                }
                if ((long)vals.size() == rows * cols) {
                    for (int ph = 0; ph < 4; ++ph) {
                        if (phase == -1 || phase == ph) {
                            shading->phase_grid[ph].rows = (uint32_t)rows;
                            shading->phase_grid[ph].cols = (uint32_t)cols;
                            shading->phase_grid[ph].gains = vals;
                        }
                    }
                }
            }
        }
    }
    std::fclose(f);
    return true;
}

static bool decode_frame_payload(const uint8_t *data, size_t size,
                                 uint32_t width, uint32_t height,
                                 uint32_t sample_bits, const char cfa[4],
                                 std::vector<uint16_t> *out_pixels) {
    const size_t n_px = (size_t)width * height;
    out_pixels->resize(n_px);
    if (size >= 4 && std::memcmp(data, GPR_BAYER_AN02_MAGIC, 4) == 0) {
        return gpr_bayer_an02_decode(data, size, out_pixels->data(),
                                     width, height, sample_bits) == GPR_AN_OK;
    }
    if (size >= 4 && std::memcmp(data, GPR_BAYER_ANSCOMBE_MAGIC, 4) == 0) {
        return gpr_bayer_anscombe_decode(data, size, out_pixels->data(),
                                         width, height, sample_bits) == GPR_AN_OK;
    }
    if (size >= 4 && std::memcmp(data, GPR_BAYER_LOSSLESS_MAGIC, 4) == 0) {
        return gpr_bayer_lossless_decode(data, size, out_pixels->data(),
                                         width, height, sample_bits) == GPR_BL_OK;
    }
    gpr_buffer compressed = { const_cast<uint8_t *>(data), size };
    gpr_buffer raw = { nullptr, 0 };
    vc5_decoder_parameters p{};
    vc5_decoder_parameters_set_default(&p);
    p.mem_alloc = std::malloc;
    p.mem_free = std::free;
    static const VC5_DECODER_PIXEL_FORMAT formats[4][3] = {
        {VC5_DECODER_PIXEL_FORMAT_RGGB_12, VC5_DECODER_PIXEL_FORMAT_RGGB_14, VC5_DECODER_PIXEL_FORMAT_RGGB_16},
        {VC5_DECODER_PIXEL_FORMAT_GBRG_12, VC5_DECODER_PIXEL_FORMAT_GBRG_14, VC5_DECODER_PIXEL_FORMAT_GBRG_16},
        {VC5_DECODER_PIXEL_FORMAT_GRBG_12, VC5_DECODER_PIXEL_FORMAT_GRBG_14, VC5_DECODER_PIXEL_FORMAT_GRBG_16},
        {VC5_DECODER_PIXEL_FORMAT_BGGR_12, VC5_DECODER_PIXEL_FORMAT_BGGR_14, VC5_DECODER_PIXEL_FORMAT_BGGR_16}
    };
    unsigned phase = 0;
    if (std::memcmp(cfa, "GBRG", 4) == 0) phase = 1;
    else if (std::memcmp(cfa, "GRBG", 4) == 0) phase = 2;
    else if (std::memcmp(cfa, "BGGR", 4) == 0) phase = 3;
    if (sample_bits != 12 && sample_bits != 14 && sample_bits != 16) return false;
    p.pixel_format = formats[phase][(sample_bits - 12) / 2];
    CODEC_ERROR err = vc5_decoder_process(&p, &compressed, &raw, nullptr);
    std::unique_ptr<void, decltype(&std::free)> owner(raw.buffer, std::free);
    if (err != CODEC_ERROR_OKAY || !raw.buffer || raw.size != n_px * 2) return false;
    std::memcpy(out_pixels->data(), raw.buffer, n_px * 2);
    return true;
}

struct FileReaderCtx {
    FILE *f = nullptr;
    static ptrdiff_t read_cb(void *user, uint8_t *dst, size_t bytes) {
        FILE *fp = static_cast<FileReaderCtx *>(user)->f;
        size_t n = std::fread(dst, 1, bytes, fp);
        if (n == 0 && std::ferror(fp)) return -1;
        return (ptrdiff_t)n;
    }
};

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float fast_gaussian(uint64_t seed) {
    uint64_t z = seed + 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    z = z ^ (z >> 31);
    int32_t sum = 0;
    for (int i = 0; i < 6; ++i) {
        sum += (int32_t)((z >> (i * 10)) & 1023ULL);
    }
    return (float)(sum - 3069) * (1.0f / 724.077f);
}

static constexpr int kLutSize = 16384;

struct RenderTables {
    float lin_in[65536];
    float cdl_lut[3][kLutSize + 1];
    float oetf_lut[kLutSize + 1];
    float oetf_max_x = 8.0f;

    void init_look(const LookSpec &look) {
        const float exp_gain = std::pow(2.0f, look.exposure_ev);
        for (int c = 0; c < 3; ++c) {
            for (int i = 0; i <= kLutSize; ++i) {
                float lin = (4.0f * (float)i) / (float)kLutSize;
                float v = std::max(0.0f, lin * exp_gain * look.slope[c] + look.offset[c]);
                cdl_lut[c][i] = (look.power[c] == 1.0f) ? v : std::pow(v, look.power[c]);
            }
        }
        const float knee = look.highlight_knee;
        oetf_max_x = (knee > 0.0f && knee < 1.0f) ? 16.0f : 1.0f;
        for (int i = 0; i <= kLutSize; ++i) {
            float x = (oetf_max_x * (float)i) / (float)kLutSize;
            if (knee > 0.0f && knee < 1.0f && x > knee) {
                float over = x - knee;
                x = knee + (1.0f - knee) * over / (over + (1.0f - knee));
            }
            x = clampf(x, 0.0f, 1.0f);
            float out = (x < 0.018f) ? (4.5f * x) : (1.099f * std::pow(x, 0.45f) - 0.099f);
            oetf_lut[i] = clampf(out, 0.0f, 1.0f);
        }
    }

    void update_input_range(float black, float white) {
        const float inv_span = 1.0f / std::max(1.0f, white - black);
        for (int v = 0; v < 65536; ++v) {
            lin_in[v] = clampf(((float)v - black) * inv_span, 0.0f, 1.0f);
        }
    }

    inline float eval_cdl(int c, float lin_0_4) const {
        float pos = clampf(lin_0_4, 0.0f, 4.0f) * ((float)kLutSize * 0.25f);
        int idx = (int)pos;
        if (idx >= kLutSize) return cdl_lut[c][kLutSize];
        float frac = pos - (float)idx;
        return cdl_lut[c][idx] + frac * (cdl_lut[c][idx + 1] - cdl_lut[c][idx]);
    }

    inline float eval_oetf(float x) const {
        if (x <= 0.0f) return 0.0f;
        if (x >= oetf_max_x) return oetf_lut[kLutSize];
        float pos = x * ((float)kLutSize / oetf_max_x);
        int idx = (int)pos;
        if (idx >= kLutSize) return oetf_lut[kLutSize];
        float frac = pos - (float)idx;
        return oetf_lut[idx] + frac * (oetf_lut[idx + 1] - oetf_lut[idx]);
    }
};

/* Stage 1: Same-color 8-neighbor hot & dead/cold Bayer defect-pixel suppression + linearization + GainMap. */
static void prepare_linear_bayer_rows(const uint16_t *bayer, uint32_t W, uint32_t H,
                                      uint32_t y0, uint32_t y1, bool enable_dpc,
                                      int32_t min_margin_adu, const RenderTables &tbl,
                                      const GainMapSampler &shading, float *out_L) {
    const bool use_gm = shading.has_any;
    for (uint32_t y = y0; y < y1; ++y) {
        const uint16_t *r0 = bayer + (size_t)y * W;
        float *dst = out_L + (size_t)y * W;
        const bool y_in = enable_dpc && (y >= 2U && y + 2U < H);
        const uint16_t *rm2 = y_in ? (bayer + (size_t)(y - 2U) * W) : nullptr;
        const uint16_t *rp2 = y_in ? (bayer + (size_t)(y + 2U) * W) : nullptr;
        const int y_phase = (int)(y & 1U) * 2;

        for (uint32_t x = 0; x < W; ++x) {
            uint16_t v = r0[x];
            if (y_in && x >= 2U && x + 2U < W) {
                int32_t c0 = rm2[x], c1 = rp2[x], c2 = r0[x - 2U], c3 = r0[x + 2U];
                int32_t d0 = rm2[x - 2U], d1 = rm2[x + 2U], d2 = rp2[x - 2U], d3 = rp2[x + 2U];
                int32_t mn4 = std::min(std::min(c0, c1), std::min(c2, c3));
                int32_t mx4 = std::max(std::max(c0, c1), std::max(c2, c3));
                int32_t mn8 = std::min(mn4, std::min(std::min(d0, d1), std::min(d2, d3)));
                int32_t mx8 = std::max(mx4, std::max(std::max(d0, d1), std::max(d2, d3)));
                int32_t margin = std::max(min_margin_adu, 16 + ((mx8 - mn8) >> 1));
                if ((int32_t)v > mx8 + margin || (int32_t)v + margin < mn8) {
                    v = (uint16_t)((c0 + c1 + c2 + c3 - mn4 - mx4 + 1) >> 1);
                }
            }
            float lin = tbl.lin_in[v];
            if (use_gm) {
                lin *= shading.sample(y_phase + (int)(x & 1U), y, x);
            }
            dst[x] = lin;
        }
    }
}

/* Stage 2A: Hamilton-Adams directional Laplacian-corrected full-resolution Green reconstruction. */
static void demosaic_ha_green_rows(const float *L, uint32_t W, uint32_t H,
                                   uint32_t y0, uint32_t y1,
                                   int ry, int rx, int by, int bx, float *out_G) {
    for (uint32_t y = y0; y < y1; ++y) {
        const uint32_t ym1 = (y >= 1U) ? (y - 1U) : ((H > 1U) ? 1U : 0U);
        const uint32_t yp1 = (y + 1U < H) ? (y + 1U) : ((H > 1U) ? (H - 2U) : (H - 1U));
        const uint32_t ym2 = (y >= 2U) ? (y - 2U) : y;
        const uint32_t yp2 = (y + 2U < H) ? (y + 2U) : y;

        const float *r0  = L + (size_t)y * W;
        const float *rm1 = L + (size_t)ym1 * W;
        const float *rp1 = L + (size_t)yp1 * W;
        const float *rm2 = L + (size_t)ym2 * W;
        const float *rp2 = L + (size_t)yp2 * W;
        float *g_out = out_G + (size_t)y * W;
        const int ypar = (int)(y & 1U);

        for (uint32_t x = 0; x < W; ++x) {
            const int xpar = (int)(x & 1U);
            if (!((ypar == ry && xpar == rx) || (ypar == by && xpar == bx))) {
                g_out[x] = r0[x];
                continue;
            }
            const uint32_t xm1 = (x >= 1U) ? (x - 1U) : ((W > 1U) ? 1U : 0U);
            const uint32_t xp1 = (x + 1U < W) ? (x + 1U) : ((W > 1U) ? (W - 2U) : (W - 1U));
            const uint32_t xm2 = (x >= 2U) ? (x - 2U) : x;
            const uint32_t xp2 = (x + 2U < W) ? (x + 2U) : x;

            const float c = r0[x];
            const float gL = r0[xm1], gR = r0[xp1], gU = rm1[x], gD = rp1[x];
            const float lapH = 2.0f * c - r0[xm2] - r0[xp2];
            const float lapV = 2.0f * c - rm2[x] - rp2[x];
            const float dH = std::fabs(gL - gR) + std::fabs(lapH);
            const float dV = std::fabs(gU - gD) + std::fabs(lapV);
            const float gH = 0.5f * (gL + gR) + 0.25f * lapH;
            const float gV = 0.5f * (gU + gD) + 0.25f * lapV;

            float g_est;
            if (dH * 1.6f < dV) g_est = gH;
            else if (dV * 1.6f < dH) g_est = gV;
            else {
                float wH = (dV + 1e-4f) / (dH + dV + 2e-4f);
                g_est = wH * gH + (1.0f - wH) * gV;
            }
            float g_min = std::min(std::min(gL, gR), std::min(gU, gD));
            float g_max = std::max(std::max(gL, gR), std::max(gU, gD));
            float slack = 0.08f * (g_max - g_min) + 0.005f;
            g_out[x] = std::max(0.0f, clampf(g_est, g_min - slack, g_max + slack));
        }
    }
}

static inline void grade_pixel_to_rgb48(float R, float G, float B,
                                        const float mw[9], const LookSpec &look,
                                        const RenderTables &tbl, bool has_sat, bool has_grain,
                                        uint64_t g_base, uint32_t y, uint32_t x, uint16_t *dst3) {
    float lr = clampf(mw[0] * R + mw[1] * G + mw[2] * B, 0.0f, 4.0f);
    float lg = clampf(mw[3] * R + mw[4] * G + mw[5] * B, 0.0f, 4.0f);
    float lb = clampf(mw[6] * R + mw[7] * G + mw[8] * B, 0.0f, 4.0f);

    float cr = tbl.eval_cdl(0, lr);
    float cg = tbl.eval_cdl(1, lg);
    float cb = tbl.eval_cdl(2, lb);

    if (has_sat) {
        float luma = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
        cr = std::max(0.0f, luma + look.saturation * (cr - luma));
        cg = std::max(0.0f, luma + look.saturation * (cg - luma));
        cb = std::max(0.0f, luma + look.saturation * (cb - luma));
    }

    float or_v = tbl.eval_oetf(cr);
    float og_v = tbl.eval_oetf(cg);
    float ob_v = tbl.eval_oetf(cb);

    if (has_grain) {
        float n = fast_gaussian(g_base ^ ((uint64_t)y * 65537ULL + (uint64_t)x)) * look.grain_sigma;
        float mid = (4.0f / 3.0f) * (or_v * (1.0f - or_v) + og_v * (1.0f - og_v) + ob_v * (1.0f - ob_v));
        or_v = clampf(or_v + n * mid, 0.0f, 1.0f);
        og_v = clampf(og_v + n * mid, 0.0f, 1.0f);
        ob_v = clampf(ob_v + n * mid, 0.0f, 1.0f);
    }

    dst3[0] = (uint16_t)(or_v * 65535.0f + 0.5f);
    dst3[1] = (uint16_t)(og_v * 65535.0f + 0.5f);
    dst3[2] = (uint16_t)(ob_v * 65535.0f + 0.5f);
}

/* Stage 2B: Color-difference (R-G, B-G) reconstruction on Hamilton-Adams Green + Look grading. */
static void render_ha_rows(const float *L, const float *G_plane, uint32_t width, uint32_t height,
                           uint32_t y0, uint32_t y1, int ry, int rx, int by, int bx,
                           const float mw[9], const LookSpec &look, const RenderTables &tbl,
                           uint64_t frame_idx, uint16_t *out_rgb48) {
    const bool has_sat = (std::fabs(look.saturation - 1.0f) > 1e-6f);
    const bool has_grain = (look.grain_sigma > 0.0f);
    const uint64_t g_base = (look.grain_seed + frame_idx) * 0x9e3779b97f4a7c15ULL;

    for (uint32_t y = y0; y < y1; ++y) {
        const uint32_t y_pr = std::min((y > 0) ? (y - 1) : (uint32_t)ry, height - 1);
        const uint32_t y_nr = std::min((y + 1 < height) ? (y + 1) : ((height - 2) + (uint32_t)ry), height - 1);
        const uint32_t y_pb = std::min((y > 0) ? (y - 1) : (uint32_t)by, height - 1);
        const uint32_t y_nb = std::min((y + 1 < height) ? (y + 1) : ((height - 2) + (uint32_t)by), height - 1);

        const float *L0  = L + (size_t)y * width,    *G0  = G_plane + (size_t)y * width;
        const float *Lpr = L + (size_t)y_pr * width, *Gpr = G_plane + (size_t)y_pr * width;
        const float *Lnr = L + (size_t)y_nr * width, *Gnr = G_plane + (size_t)y_nr * width;
        const float *Lpb = L + (size_t)y_pb * width, *Gpb = G_plane + (size_t)y_pb * width;
        const float *Lnb = L + (size_t)y_nb * width, *Gnb = G_plane + (size_t)y_nb * width;

        uint16_t *dst = out_rgb48 + (size_t)y * width * 3;
        const int ypar = (int)(y & 1U);

        for (uint32_t x = 0; x < width; ++x) {
            const int xpar = (int)(x & 1U);
            const uint32_t x_pr = std::min((x > 0) ? (x - 1) : (uint32_t)rx, width - 1);
            const uint32_t x_nr = std::min((x + 1 < width) ? (x + 1) : ((width - 2) + (uint32_t)rx), width - 1);
            const uint32_t x_pb = std::min((x > 0) ? (x - 1) : (uint32_t)bx, width - 1);
            const uint32_t x_nb = std::min((x + 1 < width) ? (x + 1) : ((width - 2) + (uint32_t)bx), width - 1);

            const float g_here = G0[x];
            float R = 0.0f, B = 0.0f;
            if (ypar == ry && xpar == rx) {
                R = L0[x];
                float db = 0.25f * ((Lpb[x_pb] - Gpb[x_pb]) + (Lpb[x_nb] - Gpb[x_nb]) +
                                    (Lnb[x_pb] - Gnb[x_pb]) + (Lnb[x_nb] - Gnb[x_nb]));
                B = std::max(0.0f, g_here + db);
            } else if (ypar == by && xpar == bx) {
                float dr = 0.25f * ((Lpr[x_pr] - Gpr[x_pr]) + (Lpr[x_nr] - Gpr[x_nr]) +
                                    (Lnr[x_pr] - Gnr[x_pr]) + (Lnr[x_nr] - Gnr[x_nr]));
                R = std::max(0.0f, g_here + dr);
                B = L0[x];
            } else if (ypar == ry) {
                R = std::max(0.0f, g_here + 0.5f * ((L0[x_pr] - G0[x_pr]) + (L0[x_nr] - G0[x_nr])));
                B = std::max(0.0f, g_here + 0.5f * ((Lpb[x] - Gpb[x]) + (Lnb[x] - Gnb[x])));
            } else {
                R = std::max(0.0f, g_here + 0.5f * ((Lpr[x] - Gpr[x]) + (Lnr[x] - Gnr[x])));
                B = std::max(0.0f, g_here + 0.5f * ((L0[x_pb] - G0[x_pb]) + (L0[x_nb] - G0[x_nb])));
            }

            grade_pixel_to_rgb48(R, g_here, B, mw, look, tbl, has_sat, has_grain, g_base, y, x, dst + x * 3);
        }
    }
}

/* Fast bilinear demosaic fallback (--demosaic bilinear) operating on L. */
static void render_bilinear_rows(const float *L, uint32_t width, uint32_t height,
                                 uint32_t y0, uint32_t y1, int ry, int rx, int by, int bx,
                                 const float mw[9], const LookSpec &look, const RenderTables &tbl,
                                 uint64_t frame_idx, uint16_t *out_rgb48) {
    const bool has_sat = (std::fabs(look.saturation - 1.0f) > 1e-6f);
    const bool has_grain = (look.grain_sigma > 0.0f);
    const uint64_t g_base = (look.grain_seed + frame_idx) * 0x9e3779b97f4a7c15ULL;

    for (uint32_t y = y0; y < y1; ++y) {
        const uint32_t ym1 = (y > 0) ? (y - 1) : 0;
        const uint32_t yp1 = (y + 1 < height) ? (y + 1) : (height - 1);
        const uint32_t y_pr = std::min((y > 0) ? (y - 1) : (uint32_t)ry, height - 1);
        const uint32_t y_nr = std::min((y + 1 < height) ? (y + 1) : ((height - 2) + (uint32_t)ry), height - 1);
        const uint32_t y_pb = std::min((y > 0) ? (y - 1) : (uint32_t)by, height - 1);
        const uint32_t y_nb = std::min((y + 1 < height) ? (y + 1) : ((height - 2) + (uint32_t)by), height - 1);

        const float *r0  = L + (size_t)y * width;
        const float *rm1 = L + (size_t)ym1 * width;
        const float *rp1 = L + (size_t)yp1 * width;
        const float *rpr = L + (size_t)y_pr * width;
        const float *rnr = L + (size_t)y_nr * width;
        const float *rpb = L + (size_t)y_pb * width;
        const float *rnb = L + (size_t)y_nb * width;

        uint16_t *dst = out_rgb48 + (size_t)y * width * 3;
        const int ypar = (int)(y & 1U);

        for (uint32_t x = 0; x < width; ++x) {
            const int xpar = (int)(x & 1U);
            const uint32_t xm1 = (x > 0) ? (x - 1) : 0;
            const uint32_t xp1 = (x + 1 < width) ? (x + 1) : (width - 1);
            const uint32_t x_pr = std::min((x > 0) ? (x - 1) : (uint32_t)rx, width - 1);
            const uint32_t x_nr = std::min((x + 1 < width) ? (x + 1) : ((width - 2) + (uint32_t)rx), width - 1);
            const uint32_t x_pb = std::min((x > 0) ? (x - 1) : (uint32_t)bx, width - 1);
            const uint32_t x_nb = std::min((x + 1 < width) ? (x + 1) : ((width - 2) + (uint32_t)bx), width - 1);

            float R = 0.0f, G = 0.0f, B = 0.0f;
            if (ypar == ry && xpar == rx) {
                R = r0[x];
                G = 0.25f * (rm1[x] + rp1[x] + r0[xm1] + r0[xp1]);
                B = 0.25f * (rpb[x_pb] + rpb[x_nb] + rnb[x_pb] + rnb[x_nb]);
            } else if (ypar == by && xpar == bx) {
                R = 0.25f * (rpr[x_pr] + rpr[x_nr] + rnr[x_pr] + rnr[x_nr]);
                G = 0.25f * (rm1[x] + rp1[x] + r0[xm1] + r0[xp1]);
                B = r0[x];
            } else if (ypar == ry) {
                R = 0.5f * (r0[x_pr] + r0[x_nr]);
                G = r0[x];
                B = 0.5f * (rpb[x] + rnb[x]);
            } else {
                R = 0.5f * (rpr[x] + rnr[x]);
                G = r0[x];
                B = 0.5f * (r0[x_pb] + r0[x_nb]);
            }
            grade_pixel_to_rgb48(R, G, B, mw, look, tbl, has_sat, has_grain, g_base, y, x, dst + x * 3);
        }
    }
}

template <typename RowFn>
static void parallel_for_rows(uint32_t H, uint32_t eff_threads, RowFn fn) {
    if (eff_threads <= 1U) {
        fn(0U, H);
        return;
    }
    std::vector<std::thread> workers;
    workers.reserve(eff_threads - 1U);
    uint32_t rows_per = (H + eff_threads - 1U) / eff_threads;
    for (uint32_t t = 1U; t < eff_threads; ++t) {
        uint32_t y0 = t * rows_per;
        uint32_t y1 = std::min(H, y0 + rows_per);
        if (y0 >= H) break;
        workers.emplace_back([=, &fn]() { fn(y0, y1); });
    }
    fn(0U, std::min(H, rows_per));
    for (auto &th : workers) th.join();
}

} // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    const char *clip_path = nullptr;
    const char *slice_path = nullptr;
    const char *spec_path = nullptr;
    const char *out_raw_path = nullptr;
    const char *demosaic_mode = "ha";
    uint64_t slice_offset = 0, slice_size = 0;
    uint32_t slice_w = 0, slice_h = 0, slice_bits = 12;
    const char *slice_cfa = "RGGB";
    uint32_t n_threads = 4;
    bool allow_recover = false;
    bool enable_dpc = true;

    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--clip") && i + 1 < argc) clip_path = argv[++i];
        else if (!std::strcmp(argv[i], "--decode-slice") && i + 1 < argc) slice_path = argv[++i];
        else if (!std::strcmp(argv[i], "--offset") && i + 1 < argc) slice_offset = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--size") && i + 1 < argc) slice_size = std::strtoull(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--width") && i + 1 < argc) slice_w = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--height") && i + 1 < argc) slice_h = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--sample-bits") && i + 1 < argc) slice_bits = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--cfa") && i + 1 < argc) slice_cfa = argv[++i];
        else if (!std::strcmp(argv[i], "--spec") && i + 1 < argc) spec_path = argv[++i];
        else if (!std::strcmp(argv[i], "--output-raw") && i + 1 < argc) out_raw_path = argv[++i];
        else if (!std::strcmp(argv[i], "--demosaic") && i + 1 < argc) demosaic_mode = argv[++i];
        else if (!std::strcmp(argv[i], "--dpc") && i + 1 < argc) {
            const char *v = argv[++i];
            enable_dpc = (std::strcmp(v, "off") != 0 && std::strcmp(v, "0") != 0);
        }
        else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc) n_threads = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--recover")) allow_recover = true;
        else if (!std::strcmp(argv[i], "--help")) {
            std::printf("usage:\n"
                        "  gpr_render_pipe --clip clip.gvid [--spec cal_look.txt] [--demosaic ha|bilinear]\n"
                        "    [--dpc on|off] [--threads 4] [--recover] [--output-raw out.rgb48]\n"
                        "  gpr_render_pipe --decode-slice clip.gvid --offset OFF --size SZ --width W --height H --sample-bits 12 --cfa BGGR\n");
            return 0;
        }
    }

    const bool use_ha = (std::strcmp(demosaic_mode, "bilinear") != 0);
    if (std::strcmp(demosaic_mode, "ha") != 0 && std::strcmp(demosaic_mode, "bilinear") != 0) {
        std::fprintf(stderr, "gpr_render_pipe: unsupported --demosaic %s (use ha or bilinear)\n", demosaic_mode);
        return 1;
    }

    if (slice_path) {
        if (slice_size == 0 || slice_w == 0 || slice_h == 0 || std::strlen(slice_cfa) != 4) {
            std::fprintf(stderr, "gpr_render_pipe: invalid --decode-slice parameters\n");
            return 1;
        }
        FILE *f = std::fopen(slice_path, "rb");
        if (!f) {
            std::fprintf(stderr, "gpr_render_pipe: cannot open %s\n", slice_path);
            return 1;
        }
#ifdef _WIN32
        if (_fseeki64(f, (long long)slice_offset, SEEK_SET) != 0) { std::fclose(f); return 1; }
#else
        if (fseeko(f, (off_t)slice_offset, SEEK_SET) != 0) { std::fclose(f); return 1; }
#endif
        std::vector<uint8_t> comp((size_t)slice_size);
        if (std::fread(comp.data(), 1, comp.size(), f) != comp.size()) {
            std::fclose(f);
            std::fprintf(stderr, "gpr_render_pipe: truncated slice read\n");
            return 1;
        }
        std::fclose(f);
        std::vector<uint16_t> pixels;
        if (!decode_frame_payload(comp.data(), comp.size(), slice_w, slice_h, slice_bits, slice_cfa, &pixels)) {
            std::fprintf(stderr, "gpr_render_pipe: frame decode failed\n");
            return 1;
        }
        FILE *out_fp = stdout;
        if (out_raw_path && std::strcmp(out_raw_path, "-") != 0) {
            out_fp = std::fopen(out_raw_path, "wb");
            if (!out_fp) return 1;
        }
        size_t nw = std::fwrite(pixels.data(), sizeof(uint16_t), pixels.size(), out_fp);
        if (out_fp != stdout) std::fclose(out_fp);
        return (nw == pixels.size()) ? 0 : 1;
    }

    if (!clip_path) {
        std::fprintf(stderr, "gpr_render_pipe: --clip or --decode-slice is required\n");
        return 1;
    }
    if (n_threads < 1) n_threads = 1;
    if (n_threads > 16) n_threads = 16;

    LookSpec look{};
    std::vector<FrameCal> cal_frames;
    GainMapSampler shading{};
    if (spec_path && !parse_spec_file(spec_path, &look, &cal_frames, &shading)) {
        std::fprintf(stderr, "gpr_render_pipe: failed to read --spec %s\n", spec_path);
        return 1;
    }

    FileReaderCtx rctx{};
    rctx.f = std::fopen(clip_path, "rb");
    if (!rctx.f) {
        std::fprintf(stderr, "gpr_render_pipe: cannot open %s\n", clip_path);
        return 1;
    }

    gpr_gvid_reader *reader = nullptr;
    if (gpr_gvid_reader_create(FileReaderCtx::read_cb, &rctx, 0, &reader) != 0 || !reader) {
        std::fclose(rctx.f);
        std::fprintf(stderr, "gpr_render_pipe: invalid GVID header in %s\n", clip_path);
        return 1;
    }

    gpr_gvid_stream_info info{};
    gpr_gvid_reader_info(reader, &info);
    const uint32_t W = info.video.width;
    const uint32_t H = info.video.height;
    const uint32_t bits = info.video.sample_bits;
    shading.prepare(W, H);

    int ry = 0, rx = 0, by = 1, bx = 1;
    for (int i = 0; i < 4; ++i) {
        if (info.video.cfa[i] == 'R') { ry = i / 2; rx = i % 2; }
        else if (info.video.cfa[i] == 'B') { by = i / 2; bx = i % 2; }
    }

    FrameCal default_cal{};
    default_cal.black = 0.0f;
    default_cal.white = (bits == 16) ? 65535.0f : (float)((1U << bits) - 1U);

    auto tables = std::unique_ptr<RenderTables>(new RenderTables());
    tables->init_look(look);
    float prev_black = -1e9f, prev_white = -1e9f;

    FILE *out_fp = stdout;
    if (out_raw_path && std::strcmp(out_raw_path, "-") != 0) {
        out_fp = std::fopen(out_raw_path, "wb");
        if (!out_fp) {
            gpr_gvid_reader_close(reader);
            std::fclose(rctx.f);
            return 1;
        }
    }

    std::vector<uint16_t> bayer;
    std::vector<float> L_plane((size_t)W * H);
    std::vector<float> G_plane(use_ha ? ((size_t)W * H) : 0U);
    std::vector<uint16_t> rgb48((size_t)W * H * 3);
    uint64_t rendered = 0;
    int step_rc = 0;
    gpr_gvid_frame_view fview{};

    while ((step_rc = gpr_gvid_reader_next(reader, &fview)) == GPR_GVID_FRAME) {
        if (!decode_frame_payload(fview.payload, fview.payload_size, W, H, bits, info.video.cfa, &bayer)) {
            std::fprintf(stderr, "gpr_render_pipe: failed decoding frame %llu\n", (unsigned long long)rendered);
            step_rc = GPR_GVID_INVALID;
            break;
        }
        const FrameCal &fc = cal_frames.empty()
                             ? default_cal
                             : cal_frames[std::min((size_t)rendered, cal_frames.size() - 1)];
        if (fc.black != prev_black || fc.white != prev_white) {
            tables->update_input_range(fc.black, fc.white);
            prev_black = fc.black;
            prev_white = fc.white;
        }
        float mw[9];
        for (int r = 0; r < 3; ++r) {
            mw[r * 3 + 0] = fc.m[r * 3 + 0] * fc.wb[0];
            mw[r * 3 + 1] = fc.m[r * 3 + 1] * fc.wb[1];
            mw[r * 3 + 2] = fc.m[r * 3 + 2] * fc.wb[2];
        }

        const int32_t min_margin_adu = std::max<int32_t>(24, (int32_t)((fc.white - fc.black) / 96.0f));
        const uint32_t eff_threads = std::min(n_threads, std::max(1U, H / 8U));

        parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
            prepare_linear_bayer_rows(bayer.data(), W, H, y0, y1, enable_dpc,
                                      min_margin_adu, *tables, shading, L_plane.data());
        });

        if (use_ha) {
            parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                demosaic_ha_green_rows(L_plane.data(), W, H, y0, y1, ry, rx, by, bx, G_plane.data());
            });
            parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                render_ha_rows(L_plane.data(), G_plane.data(), W, H, y0, y1,
                               ry, rx, by, bx, mw, look, *tables, rendered, rgb48.data());
            });
        } else {
            parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                render_bilinear_rows(L_plane.data(), W, H, y0, y1,
                                     ry, rx, by, bx, mw, look, *tables, rendered, rgb48.data());
            });
        }

        if (std::fwrite(rgb48.data(), sizeof(uint16_t), rgb48.size(), out_fp) != rgb48.size()) {
            std::fprintf(stderr, "gpr_render_pipe: downstream rgb48le write failed\n");
            step_rc = GPR_GVID_IO;
            break;
        }
        rendered++;
    }

    if (out_fp != stdout) std::fclose(out_fp);
    bool ok = false;
    if (step_rc == GPR_GVID_DONE) {
        ok = (info.version < 3) || (gpr_gvid_reader_end_verified(reader) != 0) || allow_recover;
    } else if (allow_recover && step_rc == GPR_GVID_TRUNCATED && rendered > 0) {
        ok = true;
    }
    gpr_gvid_reader_close(reader);
    std::fclose(rctx.f);
    if (!ok || rendered == 0) {
        std::fprintf(stderr, "gpr_render_pipe: stream ended incomplete (rc=%d, rendered=%llu)\n",
                     step_rc, (unsigned long long)rendered);
        return 1;
    }
    return 0;
}
