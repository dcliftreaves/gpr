/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* High-throughput multithreaded GVID -> rgb48le calibrated renderer & single-frame slice decoder.
 *
 * Modes:
 * 1. Render pipe (default): streams a GVID v2/v3 clip (VC-5, AN01, or BL01) through
 *    full-resolution 4-CFA bilinear demosaic, per-frame DNG white-balance & D50-PCS
 *    Bradford ColorMatrix1, gpr.look.v1 (exposure, ASC-CDL, highlight knee, Rec.709 OETF,
 *    optional midtone grain) to binary rgb48le on stdout (or --output-raw) with zero temp files.
 * 2. Single-frame slice decode (--decode-slice): decodes one compressed frame at (offset, size)
 *    directly to unpacked uint16le Bayer on stdout for zero-copy virtual CinemaDNG mounts.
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

static bool parse_spec_file(const char *path, LookSpec *look, std::vector<FrameCal> *frames) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return false;
    char line[1024];
    while (std::fgets(line, sizeof(line), f)) {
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

/* Fast deterministic approx-Gaussian [-3..+3] via 6-sample Irwin-Hall on SplitMix64. */
static inline float fast_gaussian(uint64_t seed) {
    uint64_t z = seed + 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    z = z ^ (z >> 31);
    int32_t sum = 0;
    for (int i = 0; i < 6; ++i) {
        sum += (int32_t)((z >> (i * 10)) & 1023ULL);
    }
    /* Mean of 6 U[0,1023] is 3069; variance is 6 * (1024^2 - 1)/12 = 524287.5 -> std = 724.077 */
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

static void render_rows(const uint16_t *bayer, uint32_t width, uint32_t height,
                        uint32_t y0, uint32_t y1, int ry, int rx, int by, int bx,
                        const float mw[9], const LookSpec &look, const RenderTables &tbl,
                        uint64_t frame_idx, uint16_t *out_rgb48) {
    const float sat = look.saturation;
    const bool has_sat = (std::fabs(sat - 1.0f) > 1e-6f);
    const bool has_grain = (look.grain_sigma > 0.0f);
    const float g_sigma = look.grain_sigma;
    const uint64_t g_base = (look.grain_seed + frame_idx) * 0x9e3779b97f4a7c15ULL;

    for (uint32_t y = y0; y < y1; ++y) {
        const uint32_t ym1 = (y > 0) ? (y - 1) : 0;
        const uint32_t yp1 = (y + 1 < height) ? (y + 1) : (height - 1);
        /* Match numpy edge-padded half-plane interpolation at image borders:
         * if row parity != channel parity at y==0 or y==height-1, edge clamp of the
         * half-resolution subplane duplicates the nearest same-parity row! */
        const uint32_t y_prev_r = (y > 0) ? (y - 1) : (uint32_t)ry;
        const uint32_t y_next_r = (y + 1 < height) ? (y + 1) : ((height - 2) + (uint32_t)ry);
        const uint32_t y_prev_b = (y > 0) ? (y - 1) : (uint32_t)by;
        const uint32_t y_next_b = (y + 1 < height) ? (y + 1) : ((height - 2) + (uint32_t)by);

        const uint16_t *row_0  = bayer + (size_t)y * width;
        const uint16_t *row_m1 = bayer + (size_t)ym1 * width;
        const uint16_t *row_p1 = bayer + (size_t)yp1 * width;
        const uint16_t *row_pr = bayer + (size_t)std::min(y_prev_r, height - 1) * width;
        const uint16_t *row_nr = bayer + (size_t)std::min(y_next_r, height - 1) * width;
        const uint16_t *row_pb = bayer + (size_t)std::min(y_prev_b, height - 1) * width;
        const uint16_t *row_nb = bayer + (size_t)std::min(y_next_b, height - 1) * width;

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
                R = tbl.lin_in[row_0[x]];
                G = 0.25f * (tbl.lin_in[row_m1[x]] + tbl.lin_in[row_p1[x]] +
                             tbl.lin_in[row_0[xm1]] + tbl.lin_in[row_0[xp1]]);
                B = 0.25f * (tbl.lin_in[row_pb[x_pb]] + tbl.lin_in[row_pb[x_nb]] +
                             tbl.lin_in[row_nb[x_pb]] + tbl.lin_in[row_nb[x_nb]]);
            } else if (ypar == by && xpar == bx) {
                R = 0.25f * (tbl.lin_in[row_pr[x_pr]] + tbl.lin_in[row_pr[x_nr]] +
                             tbl.lin_in[row_nr[x_pr]] + tbl.lin_in[row_nr[x_nr]]);
                G = 0.25f * (tbl.lin_in[row_m1[x]] + tbl.lin_in[row_p1[x]] +
                             tbl.lin_in[row_0[xm1]] + tbl.lin_in[row_0[xp1]]);
                B = tbl.lin_in[row_0[x]];
            } else if (ypar == ry) {
                /* Green pixel on R row */
                R = 0.5f * (tbl.lin_in[row_0[x_pr]] + tbl.lin_in[row_0[x_nr]]);
                G = tbl.lin_in[row_0[x]];
                B = 0.5f * (tbl.lin_in[row_pb[x]] + tbl.lin_in[row_nb[x]]);
            } else {
                /* Green pixel on B row */
                R = 0.5f * (tbl.lin_in[row_pr[x]] + tbl.lin_in[row_nr[x]]);
                G = tbl.lin_in[row_0[x]];
                B = 0.5f * (tbl.lin_in[row_0[x_pb]] + tbl.lin_in[row_0[x_nb]]);
            }

            float lr = clampf(mw[0] * R + mw[1] * G + mw[2] * B, 0.0f, 4.0f);
            float lg = clampf(mw[3] * R + mw[4] * G + mw[5] * B, 0.0f, 4.0f);
            float lb = clampf(mw[6] * R + mw[7] * G + mw[8] * B, 0.0f, 4.0f);

            float cr = tbl.eval_cdl(0, lr);
            float cg = tbl.eval_cdl(1, lg);
            float cb = tbl.eval_cdl(2, lb);

            if (has_sat) {
                float luma = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
                cr = std::max(0.0f, luma + sat * (cr - luma));
                cg = std::max(0.0f, luma + sat * (cg - luma));
                cb = std::max(0.0f, luma + sat * (cb - luma));
            }

            float or_v = tbl.eval_oetf(cr);
            float og_v = tbl.eval_oetf(cg);
            float ob_v = tbl.eval_oetf(cb);

            if (has_grain) {
                float n = fast_gaussian(g_base ^ ((uint64_t)y * 65537ULL + (uint64_t)x)) * g_sigma;
                float mid = (4.0f / 3.0f) * (or_v * (1.0f - or_v) + og_v * (1.0f - og_v) + ob_v * (1.0f - ob_v));
                or_v = clampf(or_v + n * mid, 0.0f, 1.0f);
                og_v = clampf(og_v + n * mid, 0.0f, 1.0f);
                ob_v = clampf(ob_v + n * mid, 0.0f, 1.0f);
            }

            dst[x * 3 + 0] = (uint16_t)(or_v * 65535.0f + 0.5f);
            dst[x * 3 + 1] = (uint16_t)(og_v * 65535.0f + 0.5f);
            dst[x * 3 + 2] = (uint16_t)(ob_v * 65535.0f + 0.5f);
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
    uint64_t slice_offset = 0, slice_size = 0;
    uint32_t slice_w = 0, slice_h = 0, slice_bits = 12;
    const char *slice_cfa = "RGGB";
    uint32_t n_threads = 4;
    bool allow_recover = false;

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
        else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc) n_threads = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--recover")) allow_recover = true;
        else if (!std::strcmp(argv[i], "--help")) {
            std::printf("usage:\n"
                        "  gpr_render_pipe --clip clip.gvid [--spec cal_look.txt] [--threads 4] [--recover] [--output-raw out.rgb48]\n"
                        "  gpr_render_pipe --decode-slice clip.gvid --offset OFF --size SZ --width W --height H --sample-bits 12 --cfa BGGR\n");
            return 0;
        }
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
    if (spec_path && !parse_spec_file(spec_path, &look, &cal_frames)) {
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

        uint32_t eff_threads = std::min(n_threads, std::max(1U, H / 8U));
        if (eff_threads <= 1) {
            render_rows(bayer.data(), W, H, 0, H, ry, rx, by, bx, mw, look, *tables, rendered, rgb48.data());
        } else {
            std::vector<std::thread> workers;
            workers.reserve(eff_threads - 1);
            uint32_t rows_per = (H + eff_threads - 1) / eff_threads;
            for (uint32_t t = 1; t < eff_threads; ++t) {
                uint32_t y0 = t * rows_per;
                uint32_t y1 = std::min(H, y0 + rows_per);
                if (y0 >= H) break;
                workers.emplace_back(render_rows, bayer.data(), W, H, y0, y1,
                                     ry, rx, by, bx, mw, std::cref(look), std::cref(*tables),
                                     rendered, rgb48.data());
            }
            render_rows(bayer.data(), W, H, 0, std::min(H, rows_per),
                        ry, rx, by, bx, mw, look, *tables, rendered, rgb48.data());
            for (auto &th : workers) th.join();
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
