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

enum class TransferMode {
    Rec709 = 0,
    Filmic = 1,
    LogC3  = 2,
};

struct LookSpec {
    float exposure_ev = 0.0f;
    float slope[3] = {1.0f, 1.0f, 1.0f};
    float offset[3] = {0.0f, 0.0f, 0.0f};
    float power[3] = {1.0f, 1.0f, 1.0f};
    float saturation = 1.0f;
    float highlight_knee = 0.0f;
    float grain_sigma = 0.0f;
    uint64_t grain_seed = 0;
    TransferMode transfer = TransferMode::Rec709;
    bool highlight_recovery = false;
};

struct FrameCal {
    float black = 0.0f;
    float white = 4095.0f;
    float wb[3] = {1.0f, 1.0f, 1.0f};
    float m[9] = {1.0f, 0.0f, 0.0f,
                  0.0f, 1.0f, 0.0f,
                  0.0f, 0.0f, 1.0f};
    /* DNG 1.4 NoiseProfile (tag 51041) on normalized [0..1] linear domain: Var(L) = noise_s * L + noise_o */
    float noise_s = 3.0e-4f;
    float noise_o = 1.0e-6f;
};

struct WarpPlane {
    double kr[4] = {1.0, 0.0, 0.0, 0.0};
    double kt[2] = {0.0, 0.0};
    bool is_identity() const {
        return std::fabs(kr[0] - 1.0) <= 1e-6 &&
               std::fabs(kr[1]) <= 1e-7 && std::fabs(kr[2]) <= 1e-7 && std::fabs(kr[3]) <= 1e-7 &&
               std::fabs(kt[0]) <= 1e-7 && std::fabs(kt[1]) <= 1e-7;
    }
};

struct WarpSpec {
    bool active = false;
    double cx = 0.5;
    double cy = 0.5;
    WarpPlane plane[3];
    bool is_nontrivial() const {
        return active && (!plane[0].is_identity() || !plane[1].is_identity() || !plane[2].is_identity());
    }
};

struct PsfSpec {
    bool active = false;
    int ksize = 7; /* 5 or 7 */
    float kernels[3][3][49]{};
    bool has_zone[3][3]{};

    void finalize() {
        if (!active) return;
        const int n = ksize * ksize;
        const int center = (ksize / 2) * ksize + (ksize / 2);
        for (int zr = 0; zr < 3; ++zr) {
            for (int zc = 0; zc < 3; ++zc) {
                if (!has_zone[zr][zc]) {
                    std::memset(kernels[zr][zc], 0, sizeof(kernels[zr][zc]));
                    kernels[zr][zc][center] = 1.0f;
                } else {
                    float s = 0.0f;
                    for (int k = 0; k < n; ++k) s += std::max(0.0f, kernels[zr][zc][k]);
                    if (s > 1e-6f) {
                        for (int k = 0; k < n; ++k) kernels[zr][zc][k] = std::max(0.0f, kernels[zr][zc][k]) / s;
                    }
                }
            }
        }
    }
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
                            GainMapSampler *shading, WarpSpec *warp, PsfSpec *psf) {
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
            int n_read = std::sscanf(line + 6, "%f %f %f %f %f %f %f %f %f %f %f %f %f %f %f %f",
                                     &fc.black, &fc.white,
                                     &fc.wb[0], &fc.wb[1], &fc.wb[2],
                                     &fc.m[0], &fc.m[1], &fc.m[2],
                                     &fc.m[3], &fc.m[4], &fc.m[5],
                                     &fc.m[6], &fc.m[7], &fc.m[8],
                                     &fc.noise_s, &fc.noise_o);
            if (n_read >= 14) {
                if (n_read < 16) {
                    fc.noise_s = 3.0e-4f;
                    fc.noise_o = 1.0e-6f;
                }
                frames->push_back(fc);
            }
        } else if (warp && std::strncmp(line, "WARP ", 5) == 0) {
            int pl = -1;
            double cx = 0.5, cy = 0.5, kr0 = 1.0, kr1 = 0.0, kr2 = 0.0, kr3 = 0.0, kt0 = 0.0, kt1 = 0.0;
            int nw = std::sscanf(line + 5, "%d %lf %lf %lf %lf %lf %lf %lf %lf",
                                 &pl, &cx, &cy, &kr0, &kr1, &kr2, &kr3, &kt0, &kt1);
            if (nw >= 7 && pl >= -1 && pl <= 2) {
                warp->active = true;
                warp->cx = cx;
                warp->cy = cy;
                for (int c = 0; c < 3; ++c) {
                    if (pl == -1 || pl == c) {
                        warp->plane[c].kr[0] = kr0;
                        warp->plane[c].kr[1] = kr1;
                        warp->plane[c].kr[2] = kr2;
                        warp->plane[c].kr[3] = kr3;
                        warp->plane[c].kt[0] = (nw >= 9) ? kt0 : 0.0;
                        warp->plane[c].kt[1] = (nw >= 9) ? kt1 : 0.0;
                    }
                }
            }
        } else if (psf && std::strncmp(line, "PSF ", 4) == 0) {
            const char *p = line + 4;
            char *end = nullptr;
            long zr = std::strtol(p, &end, 10); p = end;
            long zc = std::strtol(p, &end, 10); p = end;
            long ks = std::strtol(p, &end, 10); p = end;
            if (zr >= 0 && zr < 3 && zc >= 0 && zc < 3 && (ks == 5 || ks == 7)) {
                int n = (int)(ks * ks);
                float vals[49]{};
                int got = 0;
                for (int k = 0; k < n; ++k) {
                    float v = std::strtof(p, &end);
                    if (end == p) break;
                    vals[k] = v;
                    p = end;
                    got++;
                }
                if (got == n) {
                    psf->active = true;
                    psf->ksize = (int)ks;
                    std::memcpy(psf->kernels[zr][zc], vals, (size_t)n * sizeof(float));
                    psf->has_zone[zr][zc] = true;
                }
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
    if (size >= 4 && std::memcmp(data, GPR_BAYER_AN03_MAGIC, 4) == 0) {
        return gpr_bayer_an03_decode(data, size, out_pixels->data(),
                                     width, height, sample_bits) == GPR_AN_OK;
    }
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
                float lin = (16.0f * (float)i) / (float)kLutSize;
                float v = std::max(0.0f, lin * exp_gain * look.slope[c] + look.offset[c]);
                cdl_lut[c][i] = (look.power[c] == 1.0f) ? v : std::pow(v, look.power[c]);
            }
        }
        if (look.transfer == TransferMode::LogC3) {
            /* ARRI LogC3 EI 800 logarithmic encoding (14+ stops headroom, 18% grey -> 0.391) */
            oetf_max_x = 16.0f;
            for (int i = 0; i <= kLutSize; ++i) {
                float x = (oetf_max_x * (float)i) / (float)kLutSize;
                float out = (x > 0.010591f)
                    ? (0.247190f * std::log10(5.555556f * x + 0.052272f) + 0.385537f)
                    : (5.367655f * x + 0.092809f);
                oetf_lut[i] = clampf(out, 0.0f, 1.0f);
            }
        } else if (look.transfer == TransferMode::Filmic) {
            /* Cinema soft-knee rational highlight shoulder (knee=0.25, +6 stops smooth headroom) -> Rec.709.
             * Preserves 18% middle grey 1:1 while keeping sunlit whites (1.0..4.0 linear) in 79%..94%
             * Rec.709 so bright feathers, clouds, and skin highlights never slam into a harsh edge. */
            const float knee = (look.highlight_knee > 0.1f && look.highlight_knee < 0.85f) ? look.highlight_knee : 0.25f;
            const float span = 1.0f - knee;
            oetf_max_x = 16.0f;
            for (int i = 0; i <= kLutSize; ++i) {
                float x = (oetf_max_x * (float)i) / (float)kLutSize;
                if (x > knee) {
                    float over = x - knee;
                    x = knee + span * (over / (over + span));
                }
                x = clampf(x, 0.0f, 1.0f);
                float out = (x < 0.018f) ? (4.5f * x) : (1.099f * std::pow(x, 0.45f) - 0.099f);
                oetf_lut[i] = clampf(out, 0.0f, 1.0f);
            }
        } else {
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
    }

    void update_input_range(float black, float white) {
        const float inv_span = 1.0f / std::max(1.0f, white - black);
        for (int v = 0; v < 65536; ++v) {
            lin_in[v] = clampf(((float)v - black) * inv_span, 0.0f, 1.0f);
        }
    }

    inline float eval_cdl(int c, float lin_0_16) const {
        float pos = clampf(lin_0_16, 0.0f, 16.0f) * ((float)kLutSize * 0.0625f);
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
    float lr = clampf(mw[0] * R + mw[1] * G + mw[2] * B, 0.0f, 16.0f);
    float lg = clampf(mw[3] * R + mw[4] * G + mw[5] * B, 0.0f, 16.0f);
    float lb = clampf(mw[6] * R + mw[7] * G + mw[8] * B, 0.0f, 16.0f);

    if (look.highlight_recovery) {
        /* Channel-selective highlight reconstruction:
         * Only channels that actually clipped in sensor space (0.90..0.99) are lifted toward
         * the unclipped WB peak `hi`, eliminating magenta/cyan cast on blown neutral/skin
         * highlights while preserving natural chroma on saturated single-channel highlights
         * (e.g. sunlit foliage). When >=2 channels clip, add a smooth neutral shoulder blend. */
        auto sstep = [](float v) -> float {
            float u = clampf((v - 0.90f) * (1.0f / 0.09f), 0.0f, 1.0f);
            return u * u * (3.0f - 2.0f * u);
        };
        float cr_c = sstep(R), cg_c = sstep(G), cb_c = sstep(B);
        if (cr_c > 0.0f || cg_c > 0.0f || cb_c > 0.0f) {
            float hi = std::max(lr, std::max(lg, lb));
            lr += cr_c * (hi - lr);
            lg += cg_c * (hi - lg);
            lb += cb_c * (hi - lb);
            /* Second-largest sensor channel detects multi-channel blow-out -> smooth neutral blend */
            float s_mid = (R + G + B) - std::max(R, std::max(G, B)) - std::min(R, std::min(G, B));
            float m_blend = sstep(s_mid) * 0.65f;
            if (m_blend > 0.0f) {
                float lum = 0.2126f * lr + 0.7152f * lg + 0.0722f * lb;
                lr += m_blend * (lum - lr);
                lg += m_blend * (lum - lg);
                lb += m_blend * (lum - lb);
            }
        }
    }

    float cr = tbl.eval_cdl(0, lr);
    float cg = tbl.eval_cdl(1, lg);
    float cb = tbl.eval_cdl(2, lb);

    if (has_sat) {
        float luma = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
        cr = std::max(0.0f, luma + look.saturation * (cr - luma));
        cg = std::max(0.0f, luma + look.saturation * (cg - luma));
        cb = std::max(0.0f, luma + look.saturation * (cb - luma));
    }

    if (look.transfer == TransferMode::Filmic) {
        /* Gentle AgX/film-style highlight desaturation starting softly above 0.40 linear */
        float lum = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
        if (lum > 0.40f) {
            float desat = 1.0f / (1.0f + 0.35f * (lum - 0.40f));
            cr = lum + desat * (cr - lum);
            cg = lum + desat * (cg - lum);
            cb = lum + desat * (cb - lum);
        }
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

/* Stage 2B: Color-difference (R-G, B-G) reconstruction on Hamilton-Adams Green + Look grading (or linear RGB). */
static void render_ha_rows(const float *L, const float *G_plane, uint32_t width, uint32_t height,
                           uint32_t y0, uint32_t y1, int ry, int rx, int by, int bx,
                           const float mw[9], const LookSpec &look, const RenderTables &tbl,
                           uint64_t frame_idx, uint16_t *out_rgb48, float *out_lin_rgb = nullptr) {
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

        uint16_t *dst = out_rgb48 ? (out_rgb48 + (size_t)y * width * 3) : nullptr;
        float *ldst = out_lin_rgb ? (out_lin_rgb + (size_t)y * width * 3) : nullptr;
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

            if (ldst) {
                ldst[x * 3 + 0] = R;
                ldst[x * 3 + 1] = g_here;
                ldst[x * 3 + 2] = B;
            } else {
                grade_pixel_to_rgb48(R, g_here, B, mw, look, tbl, has_sat, has_grain, g_base, y, x, dst + x * 3);
            }
        }
    }
}

/* Fast bilinear demosaic fallback (--demosaic bilinear) operating on L. */
static void render_bilinear_rows(const float *L, uint32_t width, uint32_t height,
                                 uint32_t y0, uint32_t y1, int ry, int rx, int by, int bx,
                                 const float mw[9], const LookSpec &look, const RenderTables &tbl,
                                 uint64_t frame_idx, uint16_t *out_rgb48, float *out_lin_rgb = nullptr) {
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

        uint16_t *dst = out_rgb48 ? (out_rgb48 + (size_t)y * width * 3) : nullptr;
        float *ldst = out_lin_rgb ? (out_lin_rgb + (size_t)y * width * 3) : nullptr;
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
            if (ldst) {
                ldst[x * 3 + 0] = R;
                ldst[x * 3 + 1] = G;
                ldst[x * 3 + 2] = B;
            } else {
                grade_pixel_to_rgb48(R, G, B, mw, look, tbl, has_sat, has_grain, g_base, y, x, dst + x * 3);
            }
        }
    }
}

/* Stage 2C: DNG 1.4 OpcodeList3 WarpRectilinear sub-pixel radial distortion & lateral CA correction + optional grading. */
static void warp_and_grade_rows(const float *rgb_lin, uint32_t W, uint32_t H,
                                uint32_t y0, uint32_t y1, const WarpSpec &warp,
                                const float mw[9], const LookSpec &look, const RenderTables &tbl,
                                uint64_t frame_idx, uint16_t *out_rgb48, float *out_lin_rgb = nullptr) {
    const bool has_sat = (std::fabs(look.saturation - 1.0f) > 1e-6f);
    const bool has_grain = (look.grain_sigma > 0.0f);
    const uint64_t g_base = (look.grain_seed + frame_idx) * 0x9e3779b97f4a7c15ULL;

    const float max_x = (float)(W > 1U ? (W - 1U) : 1U);
    const float max_y = (float)(H > 1U ? (H - 1U) : 1U);
    const float cx_px = (float)(warp.cx * (double)max_x);
    const float cy_px = (float)(warp.cy * (double)max_y);
    const float mx = std::max(cx_px, max_x - cx_px);
    const float my = std::max(cy_px, max_y - cy_px);
    const float m = std::sqrt(std::max(1.0f, mx * mx + my * my));
    const float inv_m = 1.0f / m;
    const bool id_c[3] = {
        warp.plane[0].is_identity(),
        warp.plane[1].is_identity(),
        warp.plane[2].is_identity()
    };

    for (uint32_t y = y0; y < y1; ++y) {
        uint16_t *dst = out_rgb48 ? (out_rgb48 + (size_t)y * W * 3) : nullptr;
        float *ldst = out_lin_rgb ? (out_lin_rgb + (size_t)y * W * 3) : nullptr;
        const float dy_px = (float)y - cy_px;
        const float dy = dy_px * inv_m;
        for (uint32_t x = 0; x < W; ++x) {
            const float dx_px = (float)x - cx_px;
            const float dx = dx_px * inv_m;
            const float r2 = dx * dx + dy * dy;
            float ch[3];
            const size_t here = ((size_t)y * W + x) * 3;
            for (int c = 0; c < 3; ++c) {
                if (id_c[c]) {
                    ch[c] = rgb_lin[here + (size_t)c];
                    continue;
                }
                const WarpPlane &wp = warp.plane[c];
                const float f = (float)(wp.kr[0] + (double)r2 * (wp.kr[1] + (double)r2 * (wp.kr[2] + (double)r2 * wp.kr[3])));
                const float tx = (float)wp.kt[0] * (2.0f * dx * dy) + (float)wp.kt[1] * (r2 + 2.0f * dx * dx);
                const float ty = (float)wp.kt[1] * (2.0f * dx * dy) + (float)wp.kt[0] * (r2 + 2.0f * dy * dy);
                const float xs = clampf(cx_px + (f * dx + tx) * m, 0.0f, max_x);
                const float ys = clampf(cy_px + (f * dy + ty) * m, 0.0f, max_y);
                uint32_t ix0 = (uint32_t)xs, iy0 = (uint32_t)ys;
                uint32_t ix1 = std::min(ix0 + 1U, W - 1U);
                uint32_t iy1 = std::min(iy0 + 1U, H - 1U);
                float fx = xs - (float)ix0;
                float fy = ys - (float)iy0;
                float v00 = rgb_lin[((size_t)iy0 * W + ix0) * 3 + (size_t)c];
                float v01 = rgb_lin[((size_t)iy0 * W + ix1) * 3 + (size_t)c];
                float v10 = rgb_lin[((size_t)iy1 * W + ix0) * 3 + (size_t)c];
                float v11 = rgb_lin[((size_t)iy1 * W + ix1) * 3 + (size_t)c];
                float top = v00 + fx * (v01 - v00);
                float bot = v10 + fx * (v11 - v10);
                ch[c] = top + fy * (bot - top);
            }
            if (ldst) {
                ldst[x * 3 + 0] = ch[0];
                ldst[x * 3 + 1] = ch[1];
                ldst[x * 3 + 2] = ch[2];
            } else {
                grade_pixel_to_rgb48(ch[0], ch[1], ch[2], mw, look, tbl, has_sat, has_grain, g_base, y, x, dst + x * 3);
            }
        }
    }
}

/* Stage 2D: NoiseProfile-regularized spatially-varying 3x3 zone Richardson-Lucy PSF deconvolution (linear RGB). */
static inline void blend_psf_kernel(const PsfSpec &psf, uint32_t y, uint32_t x,
                                    uint32_t W, uint32_t H, float out_k[49]) {
    const float gy = clampf((H > 1U) ? ((float)y * 2.0f / (float)(H - 1U)) : 1.0f, 0.0f, 2.0f);
    const float gx = clampf((W > 1U) ? ((float)x * 2.0f / (float)(W - 1U)) : 1.0f, 0.0f, 2.0f);
    const int r0 = std::min(1, (int)gy), r1 = r0 + 1;
    const int c0 = std::min(1, (int)gx), c1 = c0 + 1;
    const float fy = gy - (float)r0;
    const float fx = gx - (float)c0;
    const float w00 = (1.0f - fx) * (1.0f - fy);
    const float w01 = fx * (1.0f - fy);
    const float w10 = (1.0f - fx) * fy;
    const float w11 = fx * fy;
    const float *k00 = psf.kernels[r0][c0];
    const float *k01 = psf.kernels[r0][c1];
    const float *k10 = psf.kernels[r1][c0];
    const float *k11 = psf.kernels[r1][c1];
    const int n = psf.ksize * psf.ksize;
    for (int i = 0; i < n; ++i) {
        out_k[i] = w00 * k00[i] + w01 * k01[i] + w10 * k10[i] + w11 * k11[i];
    }
}

static void psf_rl_ratio_rows(const float *obs, const float *est_u, uint32_t W, uint32_t H,
                              uint32_t y0, uint32_t y1, const PsfSpec &psf, const FrameCal &fc,
                              float *ratio_out) {
    const int ks = psf.ksize;
    const int rad = ks / 2;
    float k_loc[49];
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            blend_psf_kernel(psf, y, x, W, H, k_loc);
            float conv[3] = {0.0f, 0.0f, 0.0f};
            for (int ky = -rad; ky <= rad; ++ky) {
                int sy = std::min<int>((int)H - 1, std::max<int>(0, (int)y + ky));
                const float *row = est_u + (size_t)sy * W * 3;
                const float *kr = k_loc + (ky + rad) * ks;
                for (int kx = -rad; kx <= rad; ++kx) {
                    int sx = std::min<int>((int)W - 1, std::max<int>(0, (int)x + kx));
                    float w = kr[kx + rad];
                    const float *px = row + (size_t)sx * 3;
                    conv[0] += w * px[0];
                    conv[1] += w * px[1];
                    conv[2] += w * px[2];
                }
            }
            const size_t idx = ((size_t)y * W + x) * 3;
            for (int c = 0; c < 3; ++c) {
                float e = std::max(1e-5f, conv[c]);
                float res = obs[idx + (size_t)c] - e;
                float sig = std::sqrt(std::max(1e-8f, fc.noise_s * e + fc.noise_o));
                float gate = 1.4f * sig;
                float res_clean = (std::fabs(res) > gate) ? (res - std::copysign(gate, res)) : 0.0f;
                ratio_out[idx + (size_t)c] = clampf((e + res_clean) / e, 0.65f, 1.45f);
            }
        }
    }
}

static void psf_rl_update_rows(const float *ratio, const float *u_in, uint32_t W, uint32_t H,
                               uint32_t y0, uint32_t y1, const PsfSpec &psf, float *u_out) {
    const int ks = psf.ksize;
    const int rad = ks / 2;
    float k_loc[49];
    for (uint32_t y = y0; y < y1; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            blend_psf_kernel(psf, y, x, W, H, k_loc);
            float corr[3] = {0.0f, 0.0f, 0.0f};
            for (int ky = -rad; ky <= rad; ++ky) {
                int sy = std::min<int>((int)H - 1, std::max<int>(0, (int)y + ky));
                const float *row = ratio + (size_t)sy * W * 3;
                /* Adjoint K^T flips (ky, kx) -> (-ky, -kx) */
                const float *kr = k_loc + (rad - ky) * ks;
                for (int kx = -rad; kx <= rad; ++kx) {
                    int sx = std::min<int>((int)W - 1, std::max<int>(0, (int)x + kx));
                    float w = kr[rad - kx];
                    const float *px = row + (size_t)sx * 3;
                    corr[0] += w * px[0];
                    corr[1] += w * px[1];
                    corr[2] += w * px[2];
                }
            }
            const size_t idx = ((size_t)y * W + x) * 3;
            for (int c = 0; c < 3; ++c) {
                u_out[idx + (size_t)c] = clampf(u_in[idx + (size_t)c] * corr[c], 0.0f, 4.0f);
            }
        }
    }
}

static void grade_linear_rgb_rows(const float *rgb_lin, uint32_t W, uint32_t y0, uint32_t y1,
                                  const float mw[9], const LookSpec &look, const RenderTables &tbl,
                                  uint64_t frame_idx, uint16_t *out_rgb48) {
    const bool has_sat = (std::fabs(look.saturation - 1.0f) > 1e-6f);
    const bool has_grain = (look.grain_sigma > 0.0f);
    const uint64_t g_base = (look.grain_seed + frame_idx) * 0x9e3779b97f4a7c15ULL;
    for (uint32_t y = y0; y < y1; ++y) {
        const float *src = rgb_lin + (size_t)y * W * 3;
        uint16_t *dst = out_rgb48 + (size_t)y * W * 3;
        for (uint32_t x = 0; x < W; ++x) {
            grade_pixel_to_rgb48(src[x * 3 + 0], src[x * 3 + 1], src[x * 3 + 2],
                                 mw, look, tbl, has_sat, has_grain, g_base, y, x, dst + x * 3);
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

/* Stage 1.5: Physics-Guided Multi-Frame Same-CFA Bayer Temporal Wiener Denoiser (using DNG NoiseProfile 51041). */
struct TemporalSlot {
    uint64_t index = 0;
    bool valid = false;
    FrameCal fc{};
    std::vector<float> L;
};

struct MotionVec {
    int8_t dy = 0;
    int8_t dx = 0;
};

static void estimate_even_block_motion(const float *L_ref, const float *L_nbr,
                                       uint32_t W, uint32_t H, uint32_t n_tx, uint32_t n_ty,
                                       uint32_t ty0, uint32_t ty1, MotionVec *mv_out) {
    static const int kCoarse[8][2] = {
        {-4, 0}, {4, 0}, {0, -4}, {0, 4}, {-4, -4}, {-4, 4}, {4, -4}, {4, 4}
    };
    static const int kFine[8][2] = {
        {-2, 0}, {2, 0}, {0, -2}, {0, 2}, {-2, -2}, {-2, 2}, {2, -2}, {2, 2}
    };

    auto eval_sad = [&](uint32_t bx0, uint32_t by0, uint32_t bx1, uint32_t by1, int dy, int dx) -> float {
        if ((int)by0 + dy < 0 || (int)by1 + dy > (int)H ||
            (int)bx0 + dx < 0 || (int)bx1 + dx > (int)W) {
            return 1e30f;
        }
        float sad = 0.0f;
        for (uint32_t y = by0; y < by1; y += 2U) {
            const float *r0 = L_ref + (size_t)y * W;
            const float *rn = L_nbr + (size_t)((int)y + dy) * W + dx;
            for (uint32_t x = bx0; x < bx1; x += 2U) {
                sad += std::fabs(r0[x] - rn[x]);
            }
        }
        return sad;
    };

    for (uint32_t ty = ty0; ty < ty1; ++ty) {
        const uint32_t by0 = ty * 16U;
        const uint32_t by1 = std::min(H, by0 + 16U);
        for (uint32_t tx = 0; tx < n_tx; ++tx) {
            const uint32_t bx0 = tx * 16U;
            const uint32_t bx1 = std::min(W, bx0 + 16U);
            float best_sad = eval_sad(bx0, by0, bx1, by1, 0, 0) * 0.94f;
            int best_dy = 0, best_dx = 0;
            for (int k = 0; k < 8; ++k) {
                float s = eval_sad(bx0, by0, bx1, by1, kCoarse[k][0], kCoarse[k][1]);
                if (s < best_sad) {
                    best_sad = s;
                    best_dy = kCoarse[k][0];
                    best_dx = kCoarse[k][1];
                }
            }
            const int c_dy = best_dy, c_dx = best_dx;
            for (int k = 0; k < 8; ++k) {
                int cand_y = c_dy + kFine[k][0];
                int cand_x = c_dx + kFine[k][1];
                float s = eval_sad(bx0, by0, bx1, by1, cand_y, cand_x);
                if (s < best_sad) {
                    best_sad = s;
                    best_dy = cand_y;
                    best_dx = cand_x;
                }
            }
            mv_out[(size_t)ty * n_tx + tx] = { (int8_t)best_dy, (int8_t)best_dx };
        }
    }
}

static void denoise_temporal_bayer_rows(const TemporalSlot &ref_slot,
                                        const std::vector<const TemporalSlot *> &nbrs,
                                        const std::vector<std::vector<MotionVec>> &mvs,
                                        uint32_t W, uint32_t H, uint32_t n_tx,
                                        uint32_t y0, uint32_t y1,
                                        const GainMapSampler &shading,
                                        float strength, float *out_L) {
    const float *L_t = ref_slot.L.data();
    const bool use_gm = shading.has_any;
    const size_t n_nb = nbrs.size();
    const float str_scale = std::max(0.1f, strength);

    auto clamp_same_parity = [](int coord, int limit) -> uint32_t {
        if (coord < 0) return (uint32_t)(coord & 1);
        if (coord >= limit) {
            int top = (limit - 1);
            return (uint32_t)(((top & 1) == (coord & 1)) ? top : std::max(0, top - 1));
        }
        return (uint32_t)coord;
    };

    for (uint32_t y = y0; y < y1; ++y) {
        const uint32_t ty = y >> 4;
        const int y_phase = (int)(y & 1U) * 2;
        const uint32_t ym2 = clamp_same_parity((int)y - 2, (int)H);
        const uint32_t yp2 = clamp_same_parity((int)y + 2, (int)H);
        const float *rt_m2 = L_t + (size_t)ym2 * W;
        const float *rt_0  = L_t + (size_t)y * W;
        const float *rt_p2 = L_t + (size_t)yp2 * W;
        float *dst = out_L + (size_t)y * W;

        for (uint32_t x = 0; x < W; ++x) {
            const uint32_t tx = x >> 4;
            const uint32_t xm2 = clamp_same_parity((int)x - 2, (int)W);
            const uint32_t xp2 = clamp_same_parity((int)x + 2, (int)W);

            const float c0 = rt_0[x];
            const float mu = (1.0f / 9.0f) * (
                rt_m2[xm2] + rt_m2[x] + rt_m2[xp2] +
                rt_0[xm2]  + c0       + rt_0[xp2]  +
                rt_p2[xm2] + rt_p2[x] + rt_p2[xp2]
            );
            const float gm = use_gm ? shading.sample(y_phase + (int)(x & 1U), y, x) : 1.0f;
            const float gm2 = gm * gm;
            const float var_t = std::max(1e-8f, (ref_slot.fc.noise_s * std::max(0.0f, mu) + ref_slot.fc.noise_o) * gm2) * str_scale;

            float acc = c0;
            float w_sum = 1.0f;

            for (size_t k = 0; k < n_nb; ++k) {
                const MotionVec mv = mvs[k][(size_t)ty * n_tx + tx];
                const int yn = (int)y + (int)mv.dy;
                const int xn = (int)x + (int)mv.dx;
                if (yn < 0 || yn >= (int)H || xn < 0 || xn >= (int)W) continue;

                const float *L_k = nbrs[k]->L.data();
                const float ck = L_k[(size_t)yn * W + (uint32_t)xn];
                const float var_k = std::max(1e-8f, (nbrs[k]->fc.noise_s * std::max(0.0f, mu) + nbrs[k]->fc.noise_o) * gm2) * str_scale;
                const float var_pair = var_t + var_k;

                const float d0 = c0 - ck;
                if (d0 * d0 > 12.0f * var_pair) continue;

                float d2 = 0.0f;
                if (y >= 2U && y + 2U < H && x >= 2U && x + 2U < W &&
                    yn >= 2 && yn + 2 < (int)H && xn >= 2 && xn + 2 < (int)W) {
                    const float *rk_m2 = L_k + (size_t)(yn - 2) * W;
                    const float *rk_0  = L_k + (size_t)yn * W;
                    const float *rk_p2 = L_k + (size_t)(yn + 2) * W;
                    const uint32_t uxn = (uint32_t)xn;
                    float e0 = rt_m2[x - 2U] - rk_m2[uxn - 2U];
                    float e1 = rt_m2[x]      - rk_m2[uxn];
                    float e2 = rt_m2[x + 2U] - rk_m2[uxn + 2U];
                    float e3 = rt_0[x - 2U]  - rk_0[uxn - 2U];
                    float e5 = rt_0[x + 2U]  - rk_0[uxn + 2U];
                    float e6 = rt_p2[x - 2U] - rk_p2[uxn - 2U];
                    float e7 = rt_p2[x]      - rk_p2[uxn];
                    float e8 = rt_p2[x + 2U] - rk_p2[uxn + 2U];
                    d2 = (1.0f / 9.0f) * (e0 * e0 + e1 * e1 + e2 * e2 + e3 * e3 + d0 * d0 + e5 * e5 + e6 * e6 + e7 * e7 + e8 * e8);
                } else {
                    d2 = d0 * d0;
                }

                const float excess = std::max(0.0f, d2 - var_pair);
                float w = var_t / (var_t + 2.0f * excess);
                if (d2 > 2.2f * var_pair) {
                    w *= std::exp(-0.70f * (d2 - 2.2f * var_pair) / var_pair);
                }
                acc += w * ck;
                w_sum += w;
            }
            dst[x] = acc / w_sum;
        }
    }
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
    const char *temporal_mode = "off";
    const char *transfer_mode = "rec709";
    const char *hr_mode = "auto";
    float temporal_strength = 1.0f;
    uint64_t slice_offset = 0, slice_size = 0;
    uint32_t slice_w = 0, slice_h = 0, slice_bits = 12;
    const char *slice_cfa = "RGGB";
    uint32_t n_threads = 4;
    uint32_t psf_iters = 3;
    bool allow_recover = false;
    bool enable_dpc = true;
    bool enable_ca = true;
    bool enable_psf = true;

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
        else if (!std::strcmp(argv[i], "--transfer") && i + 1 < argc) transfer_mode = argv[++i];
        else if (!std::strcmp(argv[i], "--highlight-recovery") && i + 1 < argc) hr_mode = argv[++i];
        else if (!std::strcmp(argv[i], "--temporal-denoise") && i + 1 < argc) temporal_mode = argv[++i];
        else if (!std::strcmp(argv[i], "--temporal-strength") && i + 1 < argc) temporal_strength = std::strtof(argv[++i], nullptr);
        else if (!std::strcmp(argv[i], "--dpc") && i + 1 < argc) {
            const char *v = argv[++i];
            enable_dpc = (std::strcmp(v, "off") != 0 && std::strcmp(v, "0") != 0);
        }
        else if (!std::strcmp(argv[i], "--ca-correct") && i + 1 < argc) {
            const char *v = argv[++i];
            enable_ca = (std::strcmp(v, "off") != 0 && std::strcmp(v, "0") != 0);
        }
        else if (!std::strcmp(argv[i], "--psf-deconvolve") && i + 1 < argc) {
            const char *v = argv[++i];
            enable_psf = (std::strcmp(v, "off") != 0 && std::strcmp(v, "0") != 0);
        }
        else if (!std::strcmp(argv[i], "--psf-iters") && i + 1 < argc) {
            psf_iters = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
            if (psf_iters > 10U) psf_iters = 10U;
        }
        else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc) n_threads = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--recover")) allow_recover = true;
        else if (!std::strcmp(argv[i], "--help")) {
            std::printf("usage:\n"
                        "  gpr_render_pipe --clip clip.gvid [--spec cal_look.txt] [--demosaic ha|bilinear]\n"
                        "    [--dpc on|off] [--ca-correct on|off] [--temporal-denoise off|3f|5f]\n"
                        "    [--temporal-strength 1.0] [--threads 4] [--recover] [--output-raw out.rgb48]\n"
                        "  gpr_render_pipe --decode-slice clip.gvid --offset OFF --size SZ --width W --height H --sample-bits 12 --cfa BGGR\n");
            return 0;
        }
    }

    uint32_t temp_radius = 0;
    if (!std::strcmp(temporal_mode, "off") || !std::strcmp(temporal_mode, "0")) temp_radius = 0;
    else if (!std::strcmp(temporal_mode, "3f") || !std::strcmp(temporal_mode, "3")) temp_radius = 1;
    else if (!std::strcmp(temporal_mode, "5f") || !std::strcmp(temporal_mode, "5") ||
             !std::strcmp(temporal_mode, "on") || !std::strcmp(temporal_mode, "auto") || !std::strcmp(temporal_mode, "1")) temp_radius = 2;
    else {
        std::fprintf(stderr, "gpr_render_pipe: unsupported --temporal-denoise %s (use off, 3f, or 5f)\n", temporal_mode);
        return 1;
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
    WarpSpec warp{};
    PsfSpec psf{};
    if (spec_path && !parse_spec_file(spec_path, &look, &cal_frames, &shading, &warp, &psf)) {
        std::fprintf(stderr, "gpr_render_pipe: failed to read --spec %s\n", spec_path);
        return 1;
    }
    if (!std::strcmp(transfer_mode, "filmic")) look.transfer = TransferMode::Filmic;
    else if (!std::strcmp(transfer_mode, "logc") || !std::strcmp(transfer_mode, "logc3")) look.transfer = TransferMode::LogC3;
    else if (!std::strcmp(transfer_mode, "rec709")) look.transfer = TransferMode::Rec709;
    else {
        std::fprintf(stderr, "gpr_render_pipe: unsupported --transfer %s (use filmic, logc, or rec709)\n", transfer_mode);
        return 1;
    }
    if (!std::strcmp(hr_mode, "on") || !std::strcmp(hr_mode, "1")) look.highlight_recovery = true;
    else if (!std::strcmp(hr_mode, "off") || !std::strcmp(hr_mode, "0")) look.highlight_recovery = false;
    else look.highlight_recovery = (look.transfer != TransferMode::Rec709);
    psf.finalize();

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
    const bool use_warp = enable_ca && warp.is_nontrivial();
    const bool use_psf = enable_psf && psf.active && psf_iters > 0U;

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

    const uint32_t eff_threads = std::min(n_threads, std::max(1U, H / 8U));
    const uint32_t ring_cap = 2U * temp_radius + 1U;
    std::vector<TemporalSlot> ring(ring_cap);
    for (auto &sl : ring) sl.L.resize((size_t)W * H);

    std::vector<uint16_t> bayer;
    std::vector<float> L_work((temp_radius > 0U) ? ((size_t)W * H) : 0U);
    std::vector<float> G_plane(use_ha ? ((size_t)W * H) : 0U);
    std::vector<float> rgb_lin((use_warp || use_psf) ? ((size_t)W * H * 3U) : 0U);
    std::vector<float> rgb_lin_b((use_warp && use_psf) ? ((size_t)W * H * 3U) : 0U);
    std::vector<float> psf_u(use_psf ? ((size_t)W * H * 3U) : 0U);
    std::vector<float> psf_ratio(use_psf ? ((size_t)W * H * 3U) : 0U);
    std::vector<float> psf_next(use_psf ? ((size_t)W * H * 3U) : 0U);
    std::vector<uint16_t> rgb48((size_t)W * H * 3);
    const uint32_t n_tx = (W + 15U) / 16U;
    const uint32_t n_ty = (H + 15U) / 16U;
    std::vector<std::vector<MotionVec>> mvs(2U * temp_radius);
    for (auto &mv : mvs) mv.resize((size_t)n_tx * n_ty);

    uint64_t loaded_count = 0;
    uint64_t rendered = 0;
    int step_rc = 0;
    bool stream_finished = false;
    gpr_gvid_frame_view fview{};

    auto load_one_frame = [&]() -> bool {
        if (stream_finished) return false;
        step_rc = gpr_gvid_reader_next(reader, &fview);
        if (step_rc != GPR_GVID_FRAME) {
            stream_finished = true;
            return false;
        }
        if (!decode_frame_payload(fview.payload, fview.payload_size, W, H, bits, info.video.cfa, &bayer)) {
            std::fprintf(stderr, "gpr_render_pipe: failed decoding frame %llu\n", (unsigned long long)loaded_count);
            step_rc = GPR_GVID_INVALID;
            stream_finished = true;
            return false;
        }
        TemporalSlot &dst_slot = ring[(size_t)(loaded_count % ring_cap)];
        dst_slot.index = loaded_count;
        dst_slot.valid = true;
        dst_slot.fc = cal_frames.empty()
                      ? default_cal
                      : cal_frames[std::min((size_t)loaded_count, cal_frames.size() - 1)];
        if (dst_slot.fc.black != prev_black || dst_slot.fc.white != prev_white) {
            tables->update_input_range(dst_slot.fc.black, dst_slot.fc.white);
            prev_black = dst_slot.fc.black;
            prev_white = dst_slot.fc.white;
        }
        const int32_t min_margin_adu = std::max<int32_t>(24, (int32_t)((dst_slot.fc.white - dst_slot.fc.black) / 96.0f));
        parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
            prepare_linear_bayer_rows(bayer.data(), W, H, y0, y1, enable_dpc,
                                      min_margin_adu, *tables, shading, dst_slot.L.data());
        });
        loaded_count++;
        return true;
    };

    for (uint32_t pre = 0; pre <= temp_radius; ++pre) {
        if (!load_one_frame()) break;
    }

    while (rendered < loaded_count && step_rc != GPR_GVID_INVALID) {
        while (!stream_finished && loaded_count <= rendered + temp_radius) {
            load_one_frame();
        }
        if (step_rc == GPR_GVID_INVALID) break;

        const TemporalSlot &cur = ring[(size_t)(rendered % ring_cap)];
        const FrameCal &fc = cur.fc;
        const float *L_src = cur.L.data();

        if (temp_radius > 0U) {
            std::vector<const TemporalSlot *> nbrs;
            uint64_t lo = (rendered > temp_radius) ? (rendered - temp_radius) : (uint64_t)0;
            uint64_t hi = std::min<uint64_t>(loaded_count - 1U, rendered + temp_radius);
            for (uint64_t k = lo; k <= hi; ++k) {
                if (k == rendered) continue;
                const TemporalSlot &cand = ring[(size_t)(k % ring_cap)];
                if (cand.valid && cand.index == k) nbrs.push_back(&cand);
            }
            if (!nbrs.empty()) {
                const uint32_t mv_threads = std::min(eff_threads, std::max(1U, n_ty));
                for (size_t ni = 0; ni < nbrs.size(); ++ni) {
                    parallel_for_rows(n_ty, mv_threads, [&](uint32_t ty0, uint32_t ty1) {
                        estimate_even_block_motion(cur.L.data(), nbrs[ni]->L.data(),
                                                   W, H, n_tx, n_ty, ty0, ty1, mvs[ni].data());
                    });
                }
                parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                    denoise_temporal_bayer_rows(cur, nbrs, mvs, W, H, n_tx, y0, y1,
                                                shading, temporal_strength, L_work.data());
                });
                L_src = L_work.data();
            }
        }

        float mw[9];
        for (int r = 0; r < 3; ++r) {
            mw[r * 3 + 0] = fc.m[r * 3 + 0] * fc.wb[0];
            mw[r * 3 + 1] = fc.m[r * 3 + 1] * fc.wb[1];
            mw[r * 3 + 2] = fc.m[r * 3 + 2] * fc.wb[2];
        }

        if (use_ha) {
            parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                demosaic_ha_green_rows(L_src, W, H, y0, y1, ry, rx, by, bx, G_plane.data());
            });
            if (use_warp || use_psf) {
                parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                    render_ha_rows(L_src, G_plane.data(), W, H, y0, y1,
                                   ry, rx, by, bx, mw, look, *tables, rendered, nullptr, rgb_lin.data());
                });
            } else {
                parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                    render_ha_rows(L_src, G_plane.data(), W, H, y0, y1,
                                   ry, rx, by, bx, mw, look, *tables, rendered, rgb48.data());
                });
            }
        } else {
            if (use_warp || use_psf) {
                parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                    render_bilinear_rows(L_src, W, H, y0, y1,
                                         ry, rx, by, bx, mw, look, *tables, rendered, nullptr, rgb_lin.data());
                });
            } else {
                parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                    render_bilinear_rows(L_src, W, H, y0, y1,
                                         ry, rx, by, bx, mw, look, *tables, rendered, rgb48.data());
                });
            }
        }

        if (use_warp || use_psf) {
            const float *lin_for_psf = rgb_lin.data();
            if (use_warp && !use_psf) {
                parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                    warp_and_grade_rows(rgb_lin.data(), W, H, y0, y1, warp, mw, look, *tables, rendered, rgb48.data());
                });
            } else {
                if (use_warp) {
                    parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                        warp_and_grade_rows(rgb_lin.data(), W, H, y0, y1, warp, mw, look, *tables, rendered, nullptr, rgb_lin_b.data());
                    });
                    lin_for_psf = rgb_lin_b.data();
                }
                std::memcpy(psf_u.data(), lin_for_psf, psf_u.size() * sizeof(float));
                for (uint32_t it = 0; it < psf_iters; ++it) {
                    parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                        psf_rl_ratio_rows(lin_for_psf, psf_u.data(), W, H, y0, y1, psf, fc, psf_ratio.data());
                    });
                    parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                        psf_rl_update_rows(psf_ratio.data(), psf_u.data(), W, H, y0, y1, psf, psf_next.data());
                    });
                    psf_u.swap(psf_next);
                }
                parallel_for_rows(H, eff_threads, [&](uint32_t y0, uint32_t y1) {
                    grade_linear_rgb_rows(psf_u.data(), W, y0, y1, mw, look, *tables, rendered, rgb48.data());
                });
            }
        }

        if (std::fwrite(rgb48.data(), sizeof(uint16_t), rgb48.size(), out_fp) != rgb48.size()) {
            std::fprintf(stderr, "gpr_render_pipe: downstream rgb48le write failed\n");
            step_rc = GPR_GVID_IO;
            break;
        }
        rendered++;
        if (temp_radius == 0U && !stream_finished) {
            load_one_frame();
        }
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
