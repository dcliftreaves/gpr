/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Production libcamera -> gpr_capture cinema adapter & live web viewfinder for Raspberry Pi 5.
 *
 * Features:
 * - Negotiates uncompressed Bayer RAW (12-bit CSI-2 packed or 16-bit RP1 BYR2 -> native 12-bit)
 * - Runs an auxiliary 640x480 ISP Viewfinder stream so PiSP IPA executes live AE/AGC & AWB
 * - Empirically calibrated gain-adaptive Poisson-Gaussian noise model for Sony IMX477
 *   (2x2 binned & full 12.3MP), driving both per-frame AN01 Anscombe encoding and
 *   DNG 1.4 NoiseProfile (tag 51041)
 * - Optional zero-dependency HTTP MJPEG live viewfinder (--http-port 8080 / --live) with:
 *   focus peaking, numeric focus-peak meter, highlight zebras, 32-bin RGB histogram,
 *   live shutter/ISO/AWB controls, SSD runtime telemetry, and multi-take Record/Stop
 * - Optional synchronized ALSA WAV audio sidecar (--audio-device) aligned to CLOCK_BOOTTIME
 */
#include "gpr_capture.h"
#include "gpr_gvid.h"

#define TJE_IMPLEMENTATION
#include "tiny_jpeg.h"
#ifdef GPR_HAVE_TURBOJPEG
#include <turbojpeg.h>
#endif

#include <libcamera/libcamera.h>
#include <libcamera/control_ids.h>
#include <libcamera/formats.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace {

static std::atomic<bool> g_sigint{false};
static void handle_sigint(int) { g_sigint.store(true); }

struct RawFormatMap {
    libcamera::PixelFormat fmt;
    const char *cfa;
    uint32_t sample_bits;
    bool packed_csi2p;
};

static const RawFormatMap kFormatTable[] = {
    { libcamera::formats::SRGGB12_CSI2P, "RGGB", 12, true },
    { libcamera::formats::SGBRG12_CSI2P, "GBRG", 12, true },
    { libcamera::formats::SGRBG12_CSI2P, "GRBG", 12, true },
    { libcamera::formats::SBGGR12_CSI2P, "BGGR", 12, true },
    { libcamera::formats::SRGGB12,       "RGGB", 12, false },
    { libcamera::formats::SGBRG12,       "GBRG", 12, false },
    { libcamera::formats::SGRBG12,       "GRBG", 12, false },
    { libcamera::formats::SBGGR12,       "BGGR", 12, false },
    { libcamera::formats::SRGGB14,       "RGGB", 14, false },
    { libcamera::formats::SGBRG14,       "GBRG", 14, false },
    { libcamera::formats::SGRBG14,       "GRBG", 14, false },
    { libcamera::formats::SBGGR14,       "BGGR", 14, false },
    { libcamera::formats::SRGGB16,       "RGGB", 16, false },
    { libcamera::formats::SGBRG16,       "GBRG", 16, false },
    { libcamera::formats::SGRBG16,       "GRBG", 16, false },
    { libcamera::formats::SBGGR16,       "BGGR", 16, false },
};

static bool map_pixel_format(const libcamera::PixelFormat &fmt, RawFormatMap *out) {
    for (const auto &entry : kFormatTable) {
        if (entry.fmt == fmt) {
            *out = entry;
            return true;
        }
    }
    return false;
}

static void unpack_csi2p_12(const uint8_t *src, size_t stride, uint16_t *dst,
                            uint32_t width, uint32_t height) {
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *row = src + (size_t)y * stride;
        uint16_t *out = dst + (size_t)y * width;
        for (uint32_t x = 0; x + 1 < width; x += 2) {
            size_t off = (size_t)(x / 2) * 3;
            uint8_t b0 = row[off], b1 = row[off + 1], b2 = row[off + 2];
            out[x]     = (uint16_t)(((uint16_t)b0 << 4) | (b2 & 0x0FU));
            out[x + 1] = (uint16_t)(((uint16_t)b1 << 4) | ((b2 >> 4) & 0x0FU));
        }
    }
}

/* Pi 5 RP1 CFE BYR2/S*16 places 12-bit sensor samples in bits [15:4] with 4 zero LSBs. */
static void downshift_16_to_12(const uint8_t *src, size_t stride, uint16_t *dst,
                               uint32_t width, uint32_t height) {
    for (uint32_t y = 0; y < height; ++y) {
        const uint16_t *row = reinterpret_cast<const uint16_t *>(src + (size_t)y * stride);
        uint16_t *out = dst + (size_t)y * width;
        for (uint32_t x = 0; x < width; ++x) {
            out[x] = (uint16_t)(row[x] >> 4);
        }
    }
}

struct NoiseCalibrationOverrides {
    float step_sigma = 0.50f;
    float alpha_per_gain = 0.0f;   /* 0 = auto sensor model */
    float read_slope = 0.0f;
    float read_intercept = 0.0f;
    uint32_t caq_mode = GPR_AN03_CAQ_OFF;
};

/* Empirically calibrated Poisson-Gaussian noise curve (measured via temporal PTC on Pi 5 IMX477). */
static gpr_anscombe_params compute_sensor_anscombe(const std::string &camera_id,
                                                   uint32_t width, uint32_t sample_bits,
                                                   uint32_t black_adu, float analogue_gain,
                                                   const NoiseCalibrationOverrides &ov) {
    float g = (analogue_gain > 0.1f && analogue_gain < 256.0f) ? analogue_gain : 1.0f;
    float alpha_12 = 0.25f * g;
    float read_12 = 0.50f * g + 1.00f;

    if (ov.alpha_per_gain > 0.0f) {
        alpha_12 = ov.alpha_per_gain * g;
        read_12 = ov.read_slope * g + std::max(0.1f, ov.read_intercept);
    } else if (camera_id.find("imx477") != std::string::npos) {
        if (width <= 2028U) {
            /* 2x2 charge-averaged binned mode (2028x1520 / 2028x1080 / 1332x990) */
            alpha_12 = 0.0947f * g;
            read_12  = 0.2600f * g + 0.8200f;
        } else {
            /* Unbinned full 12.3 MP sensor readout (4056x3040) */
            alpha_12 = 0.4180f * g;
            read_12  = 0.7000f * g + 0.8500f;
        }
    } else if (camera_id.find("imx585") != std::string::npos) {
        /* Sony IMX585 STARVIS 2 dual-conversion-gain PTC (LCG < 4x gain, HCG >= 4x gain) */
        if (g < 4.0f) {
            alpha_12 = 0.1050f * g;
            read_12  = 0.3200f * g + 0.9000f;
        } else {
            float g_hcg = g / 4.0f;
            alpha_12 = 0.3400f * g_hcg;
            read_12  = 0.3500f * g_hcg + 0.7500f;
        }
    }

    float domain_scale = (sample_bits >= 12U) ? (float)(1U << (sample_bits - 12U)) : 1.0f;
    gpr_anscombe_params ap{};
    ap.black_level = black_adu;
    ap.white_level = (sample_bits == 16U) ? 65535U : ((1U << sample_bits) - 1U);
    ap.gain_alpha = std::max(0.005f, alpha_12 * domain_scale);
    ap.read_sigma = std::max(0.10f, read_12 * domain_scale);
    ap.step_sigma = (ov.step_sigma > 0.05f && ov.step_sigma <= 4.0f) ? ov.step_sigma : 0.50f;
    return ap;
}

/* Base64 + zlib helper matching tools/raw_media.py record() format. */
static std::string b64_encode(const uint8_t *data, size_t len) {
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t)data[i + 2];
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back((i + 1 < len) ? kB64[(v >> 6) & 63] : '=');
        out.push_back((i + 2 < len) ? kB64[v & 63] : '=');
    }
    return out;
}

static std::string pack_tiff_record(uint32_t code, uint32_t type, uint32_t count,
                                    const void *raw_bytes, size_t byte_len) {
    uLongf comp_cap = compressBound((uLong)byte_len);
    std::vector<uint8_t> comp(comp_cap);
    if (compress2(comp.data(), &comp_cap, static_cast<const Bytef *>(raw_bytes),
                  (uLong)byte_len, Z_DEFAULT_COMPRESSION) != Z_OK) {
        return "{}";
    }
    std::string b64 = b64_encode(comp.data(), (size_t)comp_cap);
    char hdr[96];
    std::snprintf(hdr, sizeof(hdr), "{\"code\":%u,\"type\":%u,\"count\":%u,\"data\":\"",
                  code, type, count);
    return std::string(hdr) + b64 + "\"}";
}

static void put_u16_le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put_i32_le(uint8_t *p, int32_t v) { put_u32_le(p, (uint32_t)v); }
static void put_f64_le(uint8_t *p, double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(bits >> (8 * i));
}
static void put_u32_be(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static void put_f32_be(uint8_t *p, float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    put_u32_be(p, bits);
}
static void put_f64_be(uint8_t *p, double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(bits >> (56 - 8 * i));
}

/* Parse PiSP IMX477 32x32 luminance_lut into a pre-packed DNG 1.4 OpcodeList2 (51009) 16x16 GainMap tag. */
static std::string build_imx477_lens_shading_tag(const std::string &camera_id,
                                                 uint32_t width, uint32_t height) {
    if (camera_id.find("imx477") == std::string::npos) return "";
    FILE *f = std::fopen("/usr/share/libcamera/ipa/rpi/pisp/imx477.json", "rb");
    if (!f) f = std::fopen("/usr/share/libcamera/ipa/rpi/vc4/imx477.json", "rb");
    if (!f) return "";
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 2 * 1024 * 1024) { std::fclose(f); return ""; }
    std::string txt((size_t)sz, '\0');
    if (std::fread(&txt[0], 1, (size_t)sz, f) != (size_t)sz) { std::fclose(f); return ""; }
    std::fclose(f);

    float strength = 0.8f;
    size_t sp = txt.find("\"luminance_strength\"");
    if (sp != std::string::npos) {
        size_t col = txt.find(':', sp);
        if (col != std::string::npos) {
            float sv = std::strtof(txt.c_str() + col + 1, nullptr);
            if (sv >= 0.0f && sv <= 1.0f) strength = sv;
        }
    }
    size_t lp = txt.find("\"luminance_lut\"");
    if (lp == std::string::npos) return "";
    size_t brk = txt.find('[', lp);
    if (brk == std::string::npos) return "";

    std::vector<float> lut;
    lut.reserve(1024);
    const char *p = txt.c_str() + brk + 1;
    while (*p && *p != ']') {
        while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',')) ++p;
        if (*p == ']' || !*p) break;
        char *end = nullptr;
        float val = std::strtof(p, &end);
        if (end == p) break;
        lut.push_back(val);
        p = end;
    }

    uint32_t src_r = 0, src_c = 0;
    if (lut.size() == 1024U) { src_r = 32; src_c = 32; }
    else if (lut.size() == 192U) { src_r = 12; src_c = 16; }
    else return "";

    const uint32_t dst_r = (src_r == 32) ? 16U : src_r;
    const uint32_t dst_c = (src_c == 32) ? 16U : src_c;
    std::vector<float> grid(dst_r * dst_c, 1.0f);
    for (uint32_t r = 0; r < dst_r; ++r) {
        for (uint32_t c = 0; c < dst_c; ++c) {
            float v = 1.0f;
            if (src_r == 32) {
                float fy = (float)r * 31.0f / 15.0f;
                float fx = (float)c * 31.0f / 15.0f;
                uint32_t r0 = std::min(30U, (uint32_t)fy), r1 = r0 + 1U;
                uint32_t c0 = std::min(30U, (uint32_t)fx), c1 = c0 + 1U;
                float ty = fy - (float)r0, tx = fx - (float)c0;
                float top = lut[r0 * 32 + c0] + tx * (lut[r0 * 32 + c1] - lut[r0 * 32 + c0]);
                float bot = lut[r1 * 32 + c0] + tx * (lut[r1 * 32 + c1] - lut[r1 * 32 + c0]);
                v = top + ty * (bot - top);
            } else {
                v = lut[r * src_c + c];
            }
            grid[r * dst_c + c] = 1.0f + strength * (v - 1.0f);
        }
    }
    float c_ref = 0.25f * (grid[(dst_r / 2 - 1) * dst_c + (dst_c / 2 - 1)] +
                           grid[(dst_r / 2 - 1) * dst_c + (dst_c / 2)] +
                           grid[(dst_r / 2) * dst_c + (dst_c / 2 - 1)] +
                           grid[(dst_r / 2) * dst_c + (dst_c / 2)]);
    if (c_ref <= 0.01f) c_ref = 1.0f;
    for (float &gv : grid) gv = std::max(0.25f, std::min(4.0f, gv / c_ref));

    const uint32_t body_len = 76U + (uint32_t)grid.size() * 4U;
    std::vector<uint8_t> op(20U + body_len, 0);
    put_u32_be(op.data() + 0, 1U);           /* 1 opcode */
    put_u32_be(op.data() + 4, 9U);           /* GainMap = 9 */
    put_u32_be(op.data() + 8, 0x01040000U);  /* DNG 1.4 */
    put_u32_be(op.data() + 12, 0U);          /* flags */
    put_u32_be(op.data() + 16, body_len);
    uint8_t *b = op.data() + 20;
    put_u32_be(b + 0, 0U); put_u32_be(b + 4, 0U);
    put_u32_be(b + 8, height); put_u32_be(b + 12, width);
    put_u32_be(b + 16, 0U); put_u32_be(b + 20, 1U);
    put_u32_be(b + 24, 1U); put_u32_be(b + 28, 1U);
    put_u32_be(b + 32, dst_r); put_u32_be(b + 36, dst_c);
    put_f64_be(b + 40, 1.0 / (double)(dst_r - 1));
    put_f64_be(b + 48, 1.0 / (double)(dst_c - 1));
    put_f64_be(b + 56, 0.0); put_f64_be(b + 64, 0.0);
    put_u32_be(b + 72, 1U);
    for (size_t i = 0; i < grid.size(); ++i) put_f32_be(b + 76 + i * 4U, grid[i]);
    return pack_tiff_record(51009, 7, (uint32_t)op.size(), op.data(), op.size());
}

static uint32_t scan_highest_take_index(const char *dir_path) {
    if (!dir_path) return 0;
    DIR *d = ::opendir(dir_path);
    if (!d) return 0;
    uint32_t max_idx = 0;
    while (struct dirent *ent = ::readdir(d)) {
        unsigned idx = 0;
        if (std::sscanf(ent->d_name, "take_%u_", &idx) == 1 && idx > max_idx) {
            max_idx = idx;
        }
    }
    ::closedir(d);
    return max_idx;
}

struct LoadedCameraProfile {
    bool active = false;
    std::string name;
    bool has_black4 = false;
    float black4[4] = {256.0f, 256.0f, 256.0f, 256.0f};
    std::vector<int> override_codes;
    std::vector<std::string> raw_tag_json_objects;

    bool overrides(int code) const {
        for (int c : override_codes) if (c == code) return true;
        return false;
    }
};

static bool load_camera_profile_json(const std::string &path, LoadedCameraProfile *out) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::string txt;
    char buf[4096];
    while (size_t n = std::fread(buf, 1, sizeof(buf), f)) txt.append(buf, n);
    std::fclose(f);
    if (txt.find("\"gpr.camera_profile.v1\"") == std::string::npos) return false;

    LoadedCameraProfile p{};
    p.active = true;
    size_t np = txt.find("\"profile_name\"");
    if (np != std::string::npos) {
        size_t q1 = txt.find('"', txt.find(':', np) + 1);
        size_t q2 = (q1 != std::string::npos) ? txt.find('"', q1 + 1) : std::string::npos;
        if (q1 != std::string::npos && q2 != std::string::npos) p.name = txt.substr(q1 + 1, q2 - q1 - 1);
    }
    size_t bp = txt.find("\"black_level_4\"");
    if (bp != std::string::npos) {
        size_t lb = txt.find('[', bp);
        if (lb != std::string::npos) {
            float b0 = 0, b1 = 0, b2 = 0, b3 = 0;
            if (std::sscanf(txt.c_str() + lb + 1, "%f , %f , %f , %f", &b0, &b1, &b2, &b3) == 4) {
                p.has_black4 = true;
                p.black4[0] = b0; p.black4[1] = b1; p.black4[2] = b2; p.black4[3] = b3;
            }
        }
    }
    size_t ep = txt.find("\"extra_dng_tags\"");
    if (ep != std::string::npos) {
        size_t arr0 = txt.find('[', ep);
        if (arr0 != std::string::npos) {
            int depth = 0;
            size_t obj_start = std::string::npos;
            bool in_str = false;
            for (size_t i = arr0 + 1; i < txt.size(); ++i) {
                char c = txt[i];
                if (c == '"' && (i == 0 || txt[i - 1] != '\\')) in_str = !in_str;
                if (in_str) continue;
                if (c == '{') {
                    if (depth == 0) obj_start = i;
                    depth++;
                } else if (c == '}') {
                    depth--;
                    if (depth == 0 && obj_start != std::string::npos) {
                        std::string obj = txt.substr(obj_start, i - obj_start + 1);
                        size_t cp = obj.find("\"code\"");
                        if (cp != std::string::npos) {
                            size_t col = obj.find(':', cp);
                            if (col != std::string::npos) {
                                int code = (int)std::strtol(obj.c_str() + col + 1, nullptr, 10);
                                if (code > 0) {
                                    p.override_codes.push_back(code);
                                    p.raw_tag_json_objects.push_back(obj);
                                }
                            }
                        }
                        obj_start = std::string::npos;
                    }
                } else if (c == ']' && depth == 0) {
                    break;
                }
            }
        }
    }
    *out = std::move(p);
    return true;
}

static void crop_raw_center_1to1_rgb888(const uint8_t *raw_base, uint32_t raw_stride,
                                        uint32_t raw_w, uint32_t raw_h,
                                        bool packed_csi2p, bool shift_16_to_12,
                                        uint32_t sample_bits, const char cfa[4],
                                        uint32_t black_adu, float cgr, float cgb,
                                        uint32_t *out_w, uint32_t *out_h,
                                        std::vector<uint8_t> *out_rgb) {
    const uint32_t cw = std::min(640U, raw_w & ~1U);
    const uint32_t ch = std::min(480U, raw_h & ~1U);
    const uint32_t x0 = ((raw_w - cw) / 2U) & ~1U;
    const uint32_t y0 = ((raw_h - ch) / 2U) & ~1U;
    *out_w = cw;
    *out_h = ch;
    out_rgb->resize((size_t)cw * ch * 3U);

    int ry = 0, rx = 0, by = 1, bx = 1;
    if (std::memcmp(cfa, "BGGR", 4) == 0) { by = 0; bx = 0; ry = 1; rx = 1; }
    else if (std::memcmp(cfa, "GRBG", 4) == 0) { ry = 0; rx = 1; by = 1; bx = 0; }
    else if (std::memcmp(cfa, "GBRG", 4) == 0) { by = 0; bx = 1; ry = 1; rx = 0; }

    const float white_f = (float)((1U << sample_bits) - 1U);
    const float inv_span = 1.0f / std::max(1.0f, white_f - (float)black_adu);
    const float wr = (cgr > 0.1f && cgr < 16.0f) ? cgr : 2.0f;
    const float wb = (cgb > 0.1f && cgb < 16.0f) ? cgb : 1.8f;

    auto read_px = [&](uint32_t y, uint32_t x) -> float {
        const uint8_t *row = raw_base + (size_t)y * raw_stride;
        uint16_t v = 0;
        if (packed_csi2p) {
            size_t g = x >> 1;
            const uint8_t *p = row + g * 3U;
            v = (x & 1U) ? (((uint16_t)p[1] << 4) | ((p[2] >> 4) & 0x0FU))
                         : (((uint16_t)p[0] << 4) | (p[2] & 0x0FU));
        } else {
            std::memcpy(&v, row + (size_t)x * 2U, 2);
            if (shift_16_to_12) v >>= 4;
        }
        float lin = ((float)v - (float)black_adu) * inv_span;
        return lin < 0.0f ? 0.0f : (lin > 1.0f ? 1.0f : lin);
    };

    for (uint32_t dy = 0; dy < ch; ++dy) {
        const uint32_t y = y0 + dy;
        const uint32_t ym1 = (y > 0) ? (y - 1U) : y;
        const uint32_t yp1 = (y + 1U < raw_h) ? (y + 1U) : y;
        const int ypar = (int)(y & 1U);
        uint8_t *dst = out_rgb->data() + (size_t)dy * cw * 3U;
        for (uint32_t dx = 0; dx < cw; ++dx) {
            const uint32_t x = x0 + dx;
            const uint32_t xm1 = (x > 0) ? (x - 1U) : x;
            const uint32_t xp1 = (x + 1U < raw_w) ? (x + 1U) : x;
            const int xpar = (int)(x & 1U);
            float R = 0.0f, G = 0.0f, B = 0.0f;
            float c = read_px(y, x);
            if (ypar == ry && xpar == rx) {
                R = c;
                G = 0.25f * (read_px(ym1, x) + read_px(yp1, x) + read_px(y, xm1) + read_px(y, xp1));
                B = 0.25f * (read_px(ym1, xm1) + read_px(ym1, xp1) + read_px(yp1, xm1) + read_px(yp1, xp1));
            } else if (ypar == by && xpar == bx) {
                B = c;
                G = 0.25f * (read_px(ym1, x) + read_px(yp1, x) + read_px(y, xm1) + read_px(y, xp1));
                R = 0.25f * (read_px(ym1, xm1) + read_px(ym1, xp1) + read_px(yp1, xm1) + read_px(yp1, xp1));
            } else if (ypar == ry) {
                G = c;
                R = 0.5f * (read_px(y, xm1) + read_px(y, xp1));
                B = 0.5f * (read_px(ym1, x) + read_px(yp1, x));
            } else {
                G = c;
                R = 0.5f * (read_px(ym1, x) + read_px(yp1, x));
                B = 0.5f * (read_px(y, xm1) + read_px(y, xp1));
            }
            R = std::sqrt(std::min(1.0f, R * wr));
            G = std::sqrt(std::min(1.0f, G));
            B = std::sqrt(std::min(1.0f, B * wb));
            dst[dx * 3U + 0] = (uint8_t)std::lround(R * 255.0f);
            dst[dx * 3U + 1] = (uint8_t)std::lround(G * 255.0f);
            dst[dx * 3U + 2] = (uint8_t)std::lround(B * 255.0f);
        }
    }
}

static std::string build_dng_raw_metadata(uint32_t width, uint32_t height, uint32_t sample_bits,
                                          const char *cfa, const gpr_anscombe_params &ap,
                                          float gain_r, float gain_b,
                                          const std::string &lens_shading_tag,
                                          const LoadedCameraProfile &cam_prof) {
    std::vector<std::string> tags;
    const char make[] = "Raspberry Pi";
    const char model[] = "Raspberry Pi HQ Camera IMX477";
    tags.push_back(pack_tiff_record(271, 2, sizeof(make), make, sizeof(make)));
    tags.push_back(pack_tiff_record(272, 2, sizeof(model), model, sizeof(model)));
    tags.push_back(pack_tiff_record(50708, 2, sizeof(model), model, sizeof(model)));

    uint8_t dng_ver[4] = {1, 4, 0, 0};
    uint8_t dng_back[4] = {1, 1, 0, 0};
    tags.push_back(pack_tiff_record(50706, 1, 4, dng_ver, 4));
    tags.push_back(pack_tiff_record(50707, 1, 4, dng_back, 4));

    uint8_t orient[2]; put_u16_le(orient, 1);
    tags.push_back(pack_tiff_record(274, 3, 1, orient, 2));

    uint8_t cfa_dim[4]; put_u16_le(cfa_dim, 2); put_u16_le(cfa_dim + 2, 2);
    tags.push_back(pack_tiff_record(33421, 3, 2, cfa_dim, 4));

    uint8_t cfa_pat[4];
    for (int i = 0; i < 4; ++i) cfa_pat[i] = (cfa[i] == 'R') ? 0 : ((cfa[i] == 'G') ? 1 : 2);
    tags.push_back(pack_tiff_record(33422, 1, 4, cfa_pat, 4));

    if (cam_prof.has_black4) {
        uint8_t bl_dim[4]; put_u16_le(bl_dim, 2); put_u16_le(bl_dim + 2, 2);
        tags.push_back(pack_tiff_record(50713, 3, 2, bl_dim, 4));
        uint8_t bl_rat[32];
        for (int i = 0; i < 4; ++i) {
            uint32_t num = (uint32_t)std::max(0L, std::lround(cam_prof.black4[i] * 100.0f));
            put_u32_le(bl_rat + i * 8, num);
            put_u32_le(bl_rat + i * 8 + 4, 100U);
        }
        tags.push_back(pack_tiff_record(50714, 5, 4, bl_rat, 32));
    } else {
        uint8_t bl_dim[4]; put_u16_le(bl_dim, 1); put_u16_le(bl_dim + 2, 1);
        tags.push_back(pack_tiff_record(50713, 3, 2, bl_dim, 4));
        uint8_t bl_val[4]; put_u32_le(bl_val, ap.black_level);
        tags.push_back(pack_tiff_record(50714, 4, 1, bl_val, 4));
    }

    uint8_t wl_val[4]; put_u32_le(wl_val, ap.white_level);
    tags.push_back(pack_tiff_record(50717, 4, 1, wl_val, 4));

    if (!cam_prof.overrides(50721)) {
        const int32_t cm1_num[9] = { 8545, -2891, -708, -3656, 11725, 2219, -592, 1732, 5412 };
        uint8_t cm1[72];
        for (int i = 0; i < 9; ++i) {
            put_i32_le(cm1 + i * 8, cm1_num[i]);
            put_i32_le(cm1 + i * 8 + 4, 10000);
        }
        tags.push_back(pack_tiff_record(50721, 10, 9, cm1, 72));
    }
    if (!cam_prof.overrides(50778)) {
        uint8_t ill1[2]; put_u16_le(ill1, 21); /* D65 */
        tags.push_back(pack_tiff_record(50778, 3, 1, ill1, 2));
    }

    if (!(gain_r > 0.1f && gain_r < 16.0f)) gain_r = 2.0f;
    if (!(gain_b > 0.1f && gain_b < 16.0f)) gain_b = 1.8f;
    uint8_t asn[24];
    put_u32_le(asn + 0, 10000U); put_u32_le(asn + 4, (uint32_t)std::lround(gain_r * 10000.0f));
    put_u32_le(asn + 8, 10000U); put_u32_le(asn + 12, 10000U);
    put_u32_le(asn + 16, 10000U); put_u32_le(asn + 20, (uint32_t)std::lround(gain_b * 10000.0f));
    tags.push_back(pack_tiff_record(50728, 5, 3, asn, 24));

    double span = std::max(1.0, (double)ap.white_level - (double)ap.black_level);
    double dng_s = (double)ap.gain_alpha / span;
    double dng_o = ((double)ap.read_sigma / span) * ((double)ap.read_sigma / span);
    uint8_t np_bytes[64];
    for (int plane = 0; plane < 4; ++plane) {
        put_f64_le(np_bytes + plane * 16, dng_s);
        put_f64_le(np_bytes + plane * 16 + 8, dng_o);
    }
    if (!lens_shading_tag.empty() && !cam_prof.overrides(51009)) {
        tags.push_back(lens_shading_tag);
    }
    for (const auto &raw_obj : cam_prof.raw_tag_json_objects) {
        tags.push_back(raw_obj);
    }
    tags.push_back(pack_tiff_record(51041, 12, 8, np_bytes, 64));

    std::string json = "{\"schema\":\"gpr.raw_metadata.v1\",\"width\":" + std::to_string(width) +
                       ",\"height\":" + std::to_string(height) +
                       ",\"sample_bits\":" + std::to_string(sample_bits) +
                       ",\"cfa\":\"" + std::string(cfa, 4) + "\",\"image\":[";
    for (size_t i = 0; i < tags.size(); ++i) {
        if (i) json += ",";
        json += tags[i];
    }
    json += "],\"exif\":[],\"gps\":[]}";
    return json;
}

struct FileSink {
    int fd = -1;
    static int write_cb(void *user, const uint8_t *data, size_t size) {
        int fd = static_cast<FileSink *>(user)->fd;
        const uint8_t *p = data;
        while (size > 0) {
            ssize_t n = ::write(fd, p, size);
            if (n <= 0) return -1;
            p += n;
            size -= (size_t)n;
        }
        return 0;
    }
};

static uint64_t clock_ns(clockid_t cid) {
    struct timespec ts{};
    if (::clock_gettime(cid, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct AudioRecorder {
    pid_t pid = -1;
    std::string wav_path;
    std::string sync_path;
    std::string device;
    uint64_t start_boottime_ns = 0;
    uint64_t start_monotonic_ns = 0;

    bool start(const std::string &clip_path, const std::string &alsa_dev) {
        if (alsa_dev.empty()) return false;
        device = alsa_dev;
        wav_path = clip_path + ".wav";
        sync_path = clip_path + ".audio_sync.json";
        start_boottime_ns = clock_ns(CLOCK_BOOTTIME);
        start_monotonic_ns = clock_ns(CLOCK_MONOTONIC);
        pid_t child = ::fork();
        if (child == 0) {
            ::execlp("arecord", "arecord", "-q", "-D", device.c_str(),
                     "-f", "S16_LE", "-c", "2", "-r", "48000", "-t", "wav",
                     wav_path.c_str(), (char *)nullptr);
            _exit(127);
        }
        if (child < 0) return false;
        pid = child;
        return true;
    }

    void stop(uint64_t first_video_ts_ns, uint64_t frames_written) {
        if (pid <= 0) return;
        ::kill(pid, SIGINT);
        int status = 0;
        ::waitpid(pid, &status, 0);
        pid = -1;
        FILE *f = std::fopen(sync_path.c_str(), "wb");
        if (f) {
            int64_t offset_ns = (first_video_ts_ns > 0 && start_boottime_ns > 0)
                                ? ((int64_t)first_video_ts_ns - (int64_t)start_boottime_ns) : 0;
            std::fprintf(f,
                "{\n  \"schema\": \"gpr.audio_sync.v1\",\n"
                "  \"wav_path\": \"%s\",\n  \"alsa_device\": \"%s\",\n"
                "  \"sample_rate_hz\": 48000,\n  \"channels\": 2,\n  \"format\": \"S16_LE\",\n"
                "  \"audio_start_boottime_ns\": %llu,\n  \"first_video_sensor_ts_ns\": %llu,\n"
                "  \"video_minus_audio_offset_ms\": %.3f,\n  \"video_frames\": %llu\n}\n",
                wav_path.c_str(), device.c_str(),
                (unsigned long long)start_boottime_ns,
                (unsigned long long)first_video_ts_ns,
                (double)offset_ns / 1e6,
                (unsigned long long)frames_written);
            std::fclose(f);
        }
    }
};

static uint64_t query_disk_free_bytes(const std::string &path) {
    std::string dir = path;
    auto slash = dir.find_last_of('/');
    if (slash != std::string::npos) dir = (slash == 0) ? "/" : dir.substr(0, slash);
    struct statvfs vfs{};
    if (::statvfs(dir.c_str(), &vfs) != 0) return 0;
    return (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
}

static void tje_append_vec(void *ctx, void *data, int size) {
    if (size <= 0) return;
    auto *vec = static_cast<std::vector<uint8_t> *>(ctx);
    const uint8_t *p = static_cast<const uint8_t *>(data);
    vec->insert(vec->end(), p, p + size);
}

/* Self-contained Blackmagic-inspired Universal Cinema Monitor PWA (Android, Windows, Linux, iOS). */
static const char kMonitorHtml[] = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no,viewport-fit=cover">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="black-translucent">
<meta name="apple-mobile-web-app-title" content="GPR Monitor">
<meta name="theme-color" content="#000000">
<link rel="manifest" href="/manifest.json">
<title>GPR Cinema Monitor</title>
<style>
:root{--bg:#000;--glass:rgba(8,10,14,.78);--bd:rgba(255,255,255,.14);--acc:#f97316;--red:#ef4444;--grn:#22c55e;--cyn:#22d3ee;--mut:rgba(255,255,255,.55);--mono:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;--sans:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif}
*{box-sizing:border-box;margin:0;padding:0;-webkit-tap-highlight-color:transparent;user-select:none}
html,body{width:100%;height:100%;overflow:hidden;background:#000;color:#fff;font-family:var(--sans)}
#stage{position:fixed;inset:0;background:#000;display:flex;align-items:center;justify-content:center;overflow:hidden}
#vf{width:100%;height:100%;object-fit:contain;display:block;transition:filter .15s}
#tally{position:fixed;inset:0;border:4px solid var(--red);border-radius:4px;pointer-events:none;opacity:0;transition:opacity .12s;z-index:20;box-shadow:inset 0 0 18px rgba(239,68,68,.55)}
#tally.on{opacity:1}
#guideCanvas{position:fixed;inset:0;width:100%;height:100%;pointer-events:none;z-index:8}
#zoomBadge{position:fixed;top:64px;left:16px;background:#facc15;color:#000;font:800 11px var(--mono);padding:4px 10px;border-radius:99px;z-index:25;display:none}
#toast{position:fixed;top:66px;left:50%;transform:translateX(-50%);background:rgba(12,14,18,.92);border:1px solid var(--acc);color:#fff;font:700 11px var(--mono);padding:6px 14px;border-radius:99px;z-index:40;opacity:0;pointer-events:none;transition:opacity .18s;white-space:nowrap}
#toast.show{opacity:1}
#zones{position:fixed;inset:0;pointer-events:none;z-index:9;display:none}
.zbox{position:absolute;width:22%;height:20%;border:1.5px solid var(--acc);background:rgba(0,0,0,.45);border-radius:6px;padding:4px 7px;font:700 11px var(--mono);display:flex;justify-content:space-between;align-items:flex-start}
#hud{position:fixed;inset:0;pointer-events:none;z-index:15;transition:opacity .18s}
#hud.hidden{opacity:0;pointer-events:none}
#cleanBtn{position:fixed;top:12px;right:12px;z-index:30;background:rgba(0,0,0,.65);border:1px solid var(--bd);color:#fff;font:700 10px var(--mono);padding:6px 10px;border-radius:99px;cursor:pointer;display:none}
#topbar{position:absolute;top:max(8px,env(safe-area-inset-top));left:10px;right:10px;display:flex;align-items:center;gap:6px;pointer-events:auto;overflow-x:auto;scrollbar-width:none;padding:5px 8px;background:var(--glass);backdrop-filter:blur(10px);border:1px solid var(--bd);border-radius:12px}
#topbar::-webkit-scrollbar{display:none}
.pill{background:rgba(255,255,255,.07);border:1px solid rgba(255,255,255,.10);border-radius:8px;padding:4px 8px;cursor:pointer;display:flex;flex-direction:column;align-items:flex-start;min-width:52px;flex-shrink:0}
.pill .k{font:700 8px var(--mono);color:var(--mut);letter-spacing:.4px}
.pill .v{font:800 12px var(--mono);color:#fff;white-space:nowrap}
.pill.act{background:rgba(249,115,22,.22);border-color:var(--acc)}
.pill.act .k,.pill.act .v{color:var(--acc)}
.spacer{flex:1;min-width:6px}
.tc{font:800 13px var(--mono);padding:4px 9px;border-radius:7px;background:rgba(255,255,255,.06);white-space:nowrap;flex-shrink:0}
.tc.rec{background:rgba(239,68,68,.24);color:#fca5a5;border:1px solid rgba(239,68,68,.6)}
.ssd{font:700 10px var(--mono);color:var(--mut);text-align:right;white-space:nowrap;flex-shrink:0;padding:0 4px}
#rail{position:absolute;right:max(10px,env(safe-area-inset-right));top:50%;transform:translateY(-50%);display:flex;flex-direction:column;align-items:center;gap:10px;padding:10px 7px;background:var(--glass);backdrop-filter:blur(10px);border:1px solid var(--bd);border-radius:16px;pointer-events:auto}
#recBtn{width:56px;height:56px;border-radius:50%;border:3px solid rgba(255,255,255,.88);background:transparent;display:flex;align-items:center;justify-content:center;cursor:pointer}
#recDot{width:40px;height:40px;border-radius:50%;background:var(--red);transition:all .14s}
#recBtn.rec #recDot{width:22px;height:22px;border-radius:5px;box-shadow:0 0 12px rgba(239,68,68,.8)}
.rbtn{width:44px;height:40px;border-radius:9px;background:rgba(255,255,255,.08);border:1px solid transparent;color:#fff;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:2px;cursor:pointer;font:800 8px var(--mono)}
.rbtn.act{background:rgba(249,115,22,.20);border-color:var(--acc);color:var(--acc)}
.rbtn .ic{font-size:14px;line-height:1}
#dock{position:absolute;left:10px;right:74px;bottom:max(10px,env(safe-area-inset-bottom));display:flex;align-items:flex-end;gap:8px;pointer-events:auto;flex-wrap:wrap}
#scopeBox{background:rgba(6,8,12,.86);border:1px solid var(--bd);border-radius:10px;padding:7px;display:flex;flex-direction:column;gap:5px}
.shead{display:flex;align-items:center;gap:4px;font:700 8px var(--mono)}
.stab{padding:2px 5px;border-radius:4px;background:rgba(255,255,255,.08);color:rgba(255,255,255,.7);cursor:pointer;border:none;font:700 8px var(--mono)}
.stab.act{background:var(--acc);color:#000}
#scopeCanvas{width:236px;height:78px;border-radius:6px;background:#05070a;border:1px solid rgba(255,255,255,.12);cursor:pointer;display:block}
#scopeBox.big #scopeCanvas{width:380px;height:158px}
#assists{display:flex;gap:5px;flex-wrap:wrap;align-items:center}
.apill{background:rgba(10,12,16,.80);border:1px solid var(--bd);color:#fff;font:800 10px var(--mono);padding:7px 10px;border-radius:99px;cursor:pointer}
.apill.act{background:var(--acc);border-color:var(--acc);color:#000}
#drawer{position:absolute;top:64px;left:12px;right:78px;max-width:680px;background:rgba(10,12,16,.93);backdrop-filter:blur(12px);border:1px solid rgba(255,255,255,.18);border-radius:12px;padding:12px;pointer-events:auto;display:none;z-index:25}
#drawer.open{display:block}
.dhead{display:flex;justify-content:space-between;align-items:center;margin-bottom:9px;font:800 9px var(--mono);color:var(--mut);letter-spacing:.6px}
.dclose{background:none;border:none;color:var(--mut);font-size:16px;cursor:pointer;padding:0 4px}
.drow{display:flex;gap:6px;flex-wrap:wrap;align-items:center}
.opt{background:rgba(255,255,255,.10);border:1px solid rgba(255,255,255,.12);color:#fff;font:700 11px var(--mono);padding:7px 11px;border-radius:99px;cursor:pointer}
.opt.act{background:var(--acc);border-color:var(--acc);color:#000}
.fcard{width:118px;padding:8px;border-radius:10px;background:rgba(255,255,255,.06);border:1px solid rgba(255,255,255,.14);cursor:pointer;text-align:left;color:#fff}
.fcard.act{background:rgba(249,115,22,.20);border-color:var(--acc)}
.fbadge{display:inline-block;font:900 10px var(--mono);padding:2px 6px;border-radius:4px;margin-bottom:4px}
.dnote{font:500 10px var(--sans);color:var(--mut);margin-top:7px;line-height:1.35}
.take-row{display:flex;justify-content:space-between;align-items:center;padding:6px 8px;border-radius:7px;background:rgba(255,255,255,.06);margin-bottom:5px;font:600 11px var(--mono)}
.take-row a{color:#60a5fa;text-decoration:none}
@media(max-width:640px){#scopeCanvas{width:196px;height:66px}#scopeBox.big #scopeCanvas{width:290px;height:128px}#dock{right:68px}}
</style></head><body>
<div id="stage">
  <img id="vf" src="/stream.mjpg" crossorigin="anonymous" alt="Live Viewfinder">
</div>
<canvas id="guideCanvas"></canvas>
<div id="tally"></div>
<div id="zoomBadge">1:1 RAW FOCUS ZOOM</div>
<div id="toast"></div>
<div id="zones">
  <div id="zb0" class="zbox" style="left:6%;top:14%"><span>TL</span><span id="zv0">0.0</span></div>
  <div id="zb1" class="zbox" style="right:14%;top:14%"><span>TR</span><span id="zv1">0.0</span></div>
  <div id="zb2" class="zbox" style="left:39%;top:40%"><span>CTR</span><span id="zv2">0.0</span></div>
  <div id="zb3" class="zbox" style="left:6%;bottom:20%"><span>BL</span><span id="zv3">0.0</span></div>
  <div id="zb4" class="zbox" style="right:14%;bottom:20%"><span>BR</span><span id="zv4">0.0</span></div>
</div>
<button id="cleanBtn" onclick="toggleHud()">SHOW HUD</button>

<div id="hud">
  <div id="topbar">
    <div class="pill" id="pRes" onclick="toggleDrawer('res')"><span class="k">RES</span><span class="v" id="vRes">2028×1520</span></div>
    <div class="pill" id="pFps" onclick="toggleDrawer('fps')"><span class="k">FPS</span><span class="v" id="vFps">24</span></div>
    <div class="pill" id="pShut" onclick="toggleDrawer('shutter')"><span class="k">SHUTTER</span><span class="v" id="vShut">AUTO</span></div>
    <div class="pill" id="pIso" onclick="toggleDrawer('iso')"><span class="k">ISO</span><span class="v" id="vIso">100</span></div>
    <div class="pill" id="pWb" onclick="toggleDrawer('wb')"><span class="k">WB</span><span class="v" id="vWb">5000K</span></div>
    <div class="pill" id="pLens" onclick="toggleDrawer('lens')"><span class="k">LENS</span><span class="v" id="vLens">16mm f/1.4</span></div>
    <div class="pill" id="pCodec" onclick="toggleDrawer('codec')"><span class="k">RAW</span><span class="v" id="vCodec">AN03</span></div>
    <div class="spacer"></div>
    <div class="tc" id="vTc">00:00:00:00</div>
    <div class="ssd" id="vSsd">-- GB<br>--m</div>
  </div>

  <div id="drawer">
    <div class="dhead"><span id="dTitle">CONTROL</span><button class="dclose" onclick="toggleDrawer('')">✕</button></div>
    <div id="dBody"></div>
  </div>

  <div id="rail">
    <button id="recBtn" onclick="toggleRec()" title="Record / Stop (Space)"><div id="recDot"></div></button>
    <button class="rbtn" id="rZoom" onclick="ctrl('zoom',state.focus_zoom?0:1)" title="1:1 Focus Zoom (Z)"><span class="ic">⊕</span><span>1:1</span></button>
    <button class="rbtn" id="rLook" onclick="toggleDrawer('look')" title="Film Packs & LUT"><span class="ic">◈</span><span id="rLookLbl">STD</span></button>
    <button class="rbtn" id="rTakes" onclick="toggleDrawer('takes')" title="Recorded Takes"><span class="ic">▤</span><span id="rTakesCnt">0</span></button>
    <button class="rbtn" onclick="toggleHud()" title="Clean Feed (H)"><span class="ic">◉</span><span>HUD</span></button>
  </div>

  <div id="dock">
    <div id="scopeBox">
      <div class="shead">
        <button class="stab act" data-m="0" onclick="setScope(0)">2D</button>
        <button class="stab" data-m="1" onclick="setScope(1)">HIST</button>
        <button class="stab" data-m="2" onclick="setScope(2)">WAVE</button>
        <button class="stab" data-m="3" onclick="setScope(3)">PARADE</button>
        <button class="stab" data-m="4" onclick="setScope(4)">VEC</button>
        <span style="flex:1"></span>
        <span id="scAvg" style="color:var(--mut)">AVG --%</span>
        <span id="scClip" style="color:var(--grn);margin-left:4px">OK</span>
        <button class="stab" onclick="toggleExpandScope()" title="Expand Scope" style="margin-left:3px">⤢</button>
      </div>
      <canvas id="scopeCanvas" width="240" height="128" onclick="setScope((scopeMode+1)%5)"></canvas>
    </div>
    <div id="assists">
      <button class="apill" id="aPeak" onclick="ctrl('peaking',state.peaking?0:1)">PEAK</button>
      <button class="apill" id="aFalse" onclick="ctrl('false_color',state.false_color?0:1)">FALSE</button>
      <button class="apill" id="aZebra" onclick="ctrl('zebras',state.zebras?0:1)">ZEBRA</button>
      <button class="apill" id="aEttr" onclick="triggerEttr()">ETTR</button>
      <button class="apill" id="aZones" onclick="toggleZones()">5-ZONE</button>
      <button class="apill" id="aGuide" onclick="toggleDrawer('guides')">2.39:1</button>
    </div>
  </div>
</div>

<script>
const PACKS=[
  {id:'filmic',badge:'STD',name:'Filmic Neutral',sub:'Log Highlight Rolloff',col:'#f97316',css:''},
  {id:'2383',badge:'2383',name:'Kodak 2383 Print',sub:'Rich Cinema Contrast',col:'#f59e0b',css:'contrast(1.12) saturate(1.14) sepia(0.08)'},
  {id:'chrome',badge:'CC',name:'Classic Chrome',sub:'Muted Documentary',col:'#38bdf8',css:'contrast(1.10) saturate(0.76) brightness(0.98)'},
  {id:'eterna',badge:'ET',name:'Eterna Cinema',sub:'Soft Pastel Shadows',col:'#34d399',css:'contrast(0.92) saturate(0.84) brightness(1.03)'},
  {id:'800t',badge:'800T',name:'CineStill 800T',sub:'Cool Tungsten Night',col:'#a78bfa',css:'contrast(1.08) saturate(1.12) hue-rotate(-8deg)'},
  {id:'trix',badge:'BW',name:'Tri-X 400 B&W',sub:'High-Contrast Mono',col:'#e5e7eb',css:'grayscale(1) contrast(1.22)'}
];
let state={},activeDrawer='',scopeMode=0,expandScope=false,showZones=false,cleanHud=false;
let aspectGuide='2.39:1',showThirds=false,showCrosshair=false,lookId='filmic',lookBypass=false,lastEttrHint='';
const vf=document.getElementById('vf'),sc=document.getElementById('scopeCanvas'),sctx=sc.getContext('2d');
const off=document.createElement('canvas'); off.width=192; off.height=108; const octx=off.getContext('2d',{willReadFrequently:true});
let toastT=null;
function showToast(msg){
  const t=document.getElementById('toast'); t.textContent=msg; t.classList.add('show');
  clearTimeout(toastT); toastT=setTimeout(()=>t.classList.remove('show'),2400);
}
async function ctrl(k,v){ await fetch(`/control?${k}=${encodeURIComponent(v)}`,{method:'POST'}); poll(); }
function toggleRec(){
  const was=state.recording;
  ctrl('action',was?'stop':'start').then(()=>{ if(was) setTimeout(loadTakes,600); });
}
function triggerEttr(){ ctrl('ettr','lock'); showToast('METERING 12-BIT RAW ETTR…'); }
function toggleHud(){
  cleanHud=!cleanHud;
  document.getElementById('hud').classList.toggle('hidden',cleanHud);
  document.getElementById('cleanBtn').style.display=cleanHud?'block':'none';
}
function toggleZones(){
  showZones=!showZones;
  document.getElementById('zones').style.display=showZones?'block':'none';
  document.getElementById('aZones').classList.toggle('act',showZones);
}
function toggleExpandScope(){
  expandScope=!expandScope;
  document.getElementById('scopeBox').classList.toggle('big',expandScope);
}
function setScope(m){
  scopeMode=m;
  document.querySelectorAll('.stab[data-m]').forEach(b=>b.classList.toggle('act',+b.dataset.m===m));
  renderScope();
}
function applyLookCss(){
  const p=PACKS.find(x=>x.id===lookId)||PACKS[0];
  vf.style.filter=lookBypass?'':p.css;
  document.getElementById('rLookLbl').textContent=lookBypass?'OFF':p.badge;
  document.getElementById('rLook').classList.toggle('act',!lookBypass && lookId!=='filmic');
}
function setLook(id){
  lookId=id; lookBypass=false; applyLookCss(); ctrl('look',id);
  renderDrawer();
}
function toggleDrawer(name){
  activeDrawer=(activeDrawer===name)?'':name;
  const d=document.getElementById('drawer');
  d.classList.toggle('open',!!activeDrawer);
  ['Res','Fps','Shut','Iso','Wb','Lens','Codec'].forEach(k=>document.getElementById('p'+k).classList.remove('act'));
  if(activeDrawer){
    const map={res:'Res',fps:'Fps',shutter:'Shut',iso:'Iso',wb:'Wb',lens:'Lens',codec:'Codec'};
    if(map[activeDrawer]) document.getElementById('p'+map[activeDrawer]).classList.add('act');
    renderDrawer();
    if(activeDrawer==='takes') loadTakes();
  }
}
function renderDrawer(){
  const t=document.getElementById('dTitle'), b=document.getElementById('dBody');
  if(!activeDrawer) return;
  if(activeDrawer==='res'){
    t.textContent='SENSOR RESOLUTION (RESTARTS STREAM)';
    const opts=[['2028×1520 Open Gate','2028x1520'],['2028×1080 2K DCI','2028x1080'],['4056×3040 12MP','4056x3040'],['1332×990 High-FPS','1332x990']];
    const cur=`${state.width}x${state.height}`;
    b.innerHTML=`<div class="drow">${opts.map(([l,v])=>`<button class="opt ${cur===v?'act':''}" onclick="ctrl('res','${v}');toggleDrawer('');showToast('SWITCHING TO ${v}…')">${l}</button>`).join('')}</div>`;
  }else if(activeDrawer==='fps'){
    t.textContent='FRAME RATE (FPS)';
    b.innerHTML=`<div class="drow">${[24,25,30,48,50,60].map(f=>`<button class="opt ${state.fps===f?'act':''}" onclick="ctrl('fps',${f});toggleDrawer('')">${f} fps</button>`).join('')}</div>`;
  }else if(activeDrawer==='shutter'){
    t.textContent='SHUTTER ANGLE (CINEMA)';
    const fps=state.fps||24;
    const opts=[['AUTO',0],['180°',Math.round(.5e6/fps)],['172.8°',Math.round((172.8/360)*1e6/fps)],['144°',Math.round((144/360)*1e6/fps)],['90°',Math.round(.25e6/fps)],['45°',Math.round(.125e6/fps)],['360°',Math.round(1e6/fps-500)]];
    b.innerHTML=`<div class="drow">${opts.map(([l,us])=>`<button class="opt" onclick="ctrl('shutter_us',${us});toggleDrawer('')">${l}</button>`).join('')}</div>`;
  }else if(activeDrawer==='iso'){
    t.textContent='ISO SENSITIVITY (1/3 STOP)';
    const isos=[0,100,125,160,200,250,320,400,500,640,800,1000,1250,1600];
    const cur=Math.round((state.analogue_gain||1)*100);
    b.innerHTML=`<div class="drow">${isos.map(v=>`<button class="opt ${v&&Math.abs(cur-v)<12?'act':''}" onclick="ctrl('gain',${v?(v/100).toFixed(2):0});toggleDrawer('')">${v?v:'AUTO'}</button>`).join('')}</div>`;
  }else if(activeDrawer==='wb'){
    t.textContent='WHITE BALANCE (KELVIN)';
    const ks=[2800,3200,4000,4500,5000,5600,6500];
    b.innerHTML=`<div class="drow"><button class="opt ${!state.awb_locked?'act':''}" onclick="ctrl('wb_k',0);toggleDrawer('')">AUTO</button><button class="opt ${state.awb_locked?'act':''}" onclick="ctrl('awb_lock',state.awb_locked?0:1);toggleDrawer('')">LOCK</button>${ks.map(k=>`<button class="opt" onclick="ctrl('wb_k',${k});toggleDrawer('')">${k}K</button>`).join('')}</div>`;
  }else if(activeDrawer==='lens'){
    t.textContent='LENS METADATA & OPTICAL CORRECTION';
    const lenses=[['16mm f/1.4','1.4'],['6mm f/1.2','1.2'],['35mm f/1.6','1.6'],['50mm f/1.4','1.4'],['Anamorphic 1.33x','2.0']];
    const on=state.psf_intent!==false;
    b.innerHTML=`<div class="drow">${lenses.map(([n,f])=>`<button class="opt ${state.lens===n?'act':''}" onclick="fetch('/control?lens=${encodeURIComponent(n)}&fstop=${f}',{method:'POST'}).then(()=>{poll();renderDrawer();})">${n}</button>`).join('')}</div>
      <div class="drow" style="margin-top:8px">
        <button class="opt ${on?'act':''}" onclick="ctrl('psf',${on?0:1});setTimeout(renderDrawer,250)">LENS CORRECTION: ${on?'ON':'OFF'}</button>
        <span class="opt" style="opacity:.75;cursor:default">SENSOR: ${state.sensor_model||'Sony IMX477 (12.3MP)'}</span>
      </div>
      <div class="dnote">Applies calibrated distortion, shading &amp; optical sharpness in post (RAW untouched).</div>`;
  }else if(activeDrawer==='codec'){
    t.textContent='GVID RAW CODEC';
    const cur=(state.codec||'an03').toLowerCase();
    const curCaq=(state.caq||'off').toLowerCase();
    b.innerHTML=`<div class="drow">${[['AN03','an03'],['AN02','an02'],['AN01','an01'],['BL01','bl01'],['VC-5','vc5']].map(([l,c])=>`<button class="opt ${cur===c?'act':''}" onclick="ctrl('codec','${c}');toggleDrawer('')">${l}</button>`).join('')}</div>`+
      (cur==='an03'?`<div class="dnote" style="margin-top:8px">AN03 CHROMA / RATIO (CAQ)</div><div class="drow" style="margin-top:4px">${[['4:4:4 (OFF)','off'],['MED (~10:1)','medium'],['4:2:0 (~13:1)','high']].map(([l,m])=>`<button class="opt ${curCaq===m?'act':''}" onclick="ctrl('caq','${m}');toggleDrawer('')">${l}</button>`).join('')}</div>`:'');
  }else if(activeDrawer==='look'){
    t.textContent='FILM SIMULATION PACKS (EMBEDDED IN .GVID · RAW UNTOUCHED)';
    b.innerHTML=`<div class="drow" style="margin-bottom:8px"><button class="opt ${lookBypass?'act':''}" onclick="lookBypass=!lookBypass;applyLookCss();renderDrawer()">${lookBypass?'A/B: BYPASSED (TAP TO ENABLE)':'A/B: LUT ACTIVE (TAP TO BYPASS)'}</button></div>
      <div class="drow">${PACKS.map(p=>`<button class="fcard ${!lookBypass&&lookId===p.id?'act':''}" onclick="setLook('${p.id}')"><span class="fbadge" style="background:${p.col};color:#000">${p.badge}</span><div style="font:700 12px var(--sans)">${p.name}</div><div style="font:600 9px var(--mono);color:var(--mut)">${p.sub}</div></button>`).join('')}</div>`;
  }else if(activeDrawer==='guides'){
    t.textContent='CINEMA ASPECT GUIDES & COMPOSITION';
    const gs=['OPEN GATE','2.39:1','1.85:1','16:9','4:3','9:16','OFF'];
    b.innerHTML=`<div class="drow">${gs.map(g=>`<button class="opt ${aspectGuide===g?'act':''}" onclick="aspectGuide='${g}';document.getElementById('aGuide').textContent='${g==='OFF'?'GUIDE':g}';drawGuides();renderDrawer()">${g}</button>`).join('')}</div>
      <div class="drow" style="margin-top:8px">
        <button class="opt ${showThirds?'act':''}" onclick="showThirds=!showThirds;drawGuides();renderDrawer()">3×3 THIRDS</button>
        <button class="opt ${showCrosshair?'act':''}" onclick="showCrosshair=!showCrosshair;drawGuides();renderDrawer()">CROSSHAIR</button>
      </div>`;
  }else if(activeDrawer==='takes'){
    t.textContent='RECORDED .GVID TAKES (TAP TO DOWNLOAD)';
    b.innerHTML='<div id="takesBody" class="dnote">Loading…</div>';
  }
}
async function loadTakes(){
  try{
    const r=await fetch('/takes'); const arr=await r.json();
    document.getElementById('rTakesCnt').textContent=arr.length;
    const tb=document.getElementById('takesBody');
    if(!tb) return;
    tb.innerHTML=arr.length?arr.map(t=>`<div class="take-row"><a href="/download/${encodeURIComponent(t.name)}">${t.name}</a><span>${(t.bytes/1048576).toFixed(1)} MB</span></div>`).join(''):'<div class="dnote">No takes recorded yet.</div>';
  }catch(e){}
}
function drawGuides(){
  const c=document.getElementById('guideCanvas');
  c.width=window.innerWidth; c.height=window.innerHeight;
  const ctx=c.getContext('2d'); ctx.clearRect(0,0,c.width,c.height);
  const vw=vf.naturalWidth||4, vh=vf.naturalHeight||3, va=vw/vh, ca=c.width/c.height;
  let fw=c.width, fh=c.height;
  if(va>ca) fh=c.width/va; else fw=c.height*va;
  const fx=(c.width-fw)/2, fy=(c.height-fh)/2;
  const ratios={'2.39:1':2.39,'1.85:1':1.85,'16:9':16/9,'4:3':4/3,'9:16':9/16};
  let gx=fx, gy=fy, gw=fw, gh=fh;
  if(ratios[aspectGuide]){
    const gr=ratios[aspectGuide];
    if(gr>va){ gh=fw/gr; gy=fy+(fh-gh)/2; } else { gw=fh*gr; gx=fx+(fw-gw)/2; }
    ctx.fillStyle='rgba(0,0,0,.55)';
    ctx.fillRect(0,0,c.width,gy); ctx.fillRect(0,gy+gh,c.width,c.height-gy-gh);
    ctx.fillRect(0,gy,gx,gh); ctx.fillRect(gx+gw,gy,c.width-gx-gw,gh);
    ctx.strokeStyle='rgba(255,255,255,.55)'; ctx.lineWidth=1; ctx.strokeRect(gx,gy,gw,gh);
  }
  if(showThirds){
    ctx.strokeStyle='rgba(255,255,255,.26)'; ctx.lineWidth=1; ctx.beginPath();
    for(let i=1;i<=2;i++){
      ctx.moveTo(gx+gw*i/3,gy); ctx.lineTo(gx+gw*i/3,gy+gh);
      ctx.moveTo(gx,gy+gh*i/3); ctx.lineTo(gx+gw,gy+gh*i/3);
    }
    ctx.stroke();
  }
  if(showCrosshair){
    const mx=gx+gw/2, my=gy+gh/2;
    ctx.strokeStyle='rgba(255,255,255,.55)'; ctx.lineWidth=1.2; ctx.beginPath();
    ctx.moveTo(mx-11,my); ctx.lineTo(mx+11,my); ctx.moveTo(mx,my-11); ctx.lineTo(mx,my+11); ctx.stroke();
  }
}
window.addEventListener('resize',drawGuides);
function drawGraticule(w,h){
  [[.05,'rgba(239,68,68,.45)'],[.25,'rgba(255,255,255,.14)'],[.5,'rgba(255,255,255,.22)'],[.75,'rgba(255,255,255,.14)'],[.95,'rgba(34,211,238,.32)']].forEach(([f,col])=>{
    sctx.strokeStyle=col; sctx.lineWidth=f===.5?.9:.6;
    sctx.beginPath(); sctx.moveTo(0,h*f); sctx.lineTo(w,h*f); sctx.stroke();
  });
}
function updateClipBadges(avg,clipPct,crushPct){
  document.getElementById('scAvg').textContent=`AVG ${Math.round(avg)}%`;
  const el=document.getElementById('scClip');
  if(clipPct>0.2){ el.textContent=`CLIP ${clipPct.toFixed(1)}%`; el.style.color='#ef4444'; }
  else if(crushPct>1.5){ el.textContent=`BLK ${crushPct.toFixed(1)}%`; el.style.color='#22d3ee'; }
  else { el.textContent='OK'; el.style.color='#22c55e'; }
}
function renderScope(){
  const W=sc.width, H=sc.height;
  sctx.clearRect(0,0,W,H);
  if(scopeMode===0){
    // Zero-cost 2D Smooth Luma + RGB Histogram from /status JSON
    drawGraticule(W,H);
    const hr=state.hist_r, hg=state.hist_g, hb=state.hist_b;
    if(!hr||hr.length!==32) return;
    let tot=1,cr=0,cl=0,wt=0;
    const ly=new Array(32);
    for(let i=0;i<32;i++){
      const s=hr[i]+hg[i]+hb[i]; tot+=s; wt+=i*s;
      if(i===0) cr=s; if(i===31) cl=s;
      ly[i]=(hr[i]*3+hg[i]*6+hb[i])/10;
    }
    updateClipBadges((wt/tot/31)*100,cl*100/tot,cr*100/tot);
    const mx=Math.max(1,...hr,...hg,...hb,...ly);
    const drawCurve=(arr,fill,stroke)=>{
      sctx.beginPath(); sctx.moveTo(0,H);
      for(let i=0;i<32;i++){
        const x=(i+.5)/32*W, y=H-(arr[i]/mx)*(H-4);
        if(i===0) sctx.lineTo(x,y);
        else { const px=(i-.5)/32*W, py=H-(arr[i-1]/mx)*(H-4); sctx.quadraticCurveTo(px,py,(px+x)/2,(py+y)/2); }
      }
      sctx.lineTo(W,H); sctx.closePath();
      if(fill){ sctx.fillStyle=fill; sctx.fill(); }
      if(stroke){ sctx.strokeStyle=stroke; sctx.lineWidth=1.3; sctx.stroke(); }
    };
    drawCurve(ly,'rgba(255,255,255,.22)',null);
    drawCurve(hr,'rgba(239,68,68,.18)','rgba(255,80,74,.95)');
    drawCurve(hg,'rgba(34,197,94,.18)','rgba(72,235,115,.95)');
    drawCurve(hb,'rgba(59,130,246,.18)','rgba(82,158,255,.95)');
    return;
  }
  // Pixel-density scopes (HIST / WAVE / PARADE / VEC) computed locally from live <img>
  try{ octx.drawImage(vf,0,0,off.width,off.height); }catch(e){ return; }
  const px=octx.getImageData(0,0,off.width,off.height).data;
  const sw=off.width, sh=off.height, n=sw*sh;
  let sumY=0,cl=0,cr=0;
  for(let i=0;i<px.length;i+=4){
    const r=px[i],g=px[i+1],b=px[i+2];
    sumY+=(54*r+183*g+19*b)>>8;
    if(r>=250||g>=250||b>=250) cl++;
    if(r<=5&&g<=5&&b<=5) cr++;
  }
  updateClipBadges(sumY/n/255*100,cl*100/n,cr*100/n);
  const img=sctx.createImageData(W,H), out=img.data;
  if(scopeMode===1){
    const hr=new Float32Array(W),hg=new Float32Array(W),hb=new Float32Array(W),hy=new Float32Array(W);
    for(let i=0;i<px.length;i+=4){
      const r=px[i],g=px[i+1],b=px[i+2],y=(54*r+183*g+19*b)>>8;
      hr[(r*(W-1)/255)|0]++; hg[(g*(W-1)/255)|0]++; hb[(b*(W-1)/255)|0]++; hy[(y*(W-1)/255)|0]++;
    }
    let pk=1; for(let i=4;i<W-4;i++) pk=Math.max(pk,hr[i],hg[i],hb[i],hy[i]); pk*=1.1;
    for(let x=0;x<W;x++){
      const tr=H-1-Math.min(H-2,(hr[x]/pk*(H-4))|0), tg=H-1-Math.min(H-2,(hg[x]/pk*(H-4))|0), tb=H-1-Math.min(H-2,(hb[x]/pk*(H-4))|0), ty=H-1-Math.min(H-2,(hy[x]/pk*(H-4))|0);
      for(let y=0;y<H;y++){
        let rf=0,gf=0,bf=0;
        if(y>=ty){rf+=.22;gf+=.22;bf+=.22;}
        if(y>=tr){rf=Math.min(1,rf+(y<=tr+1?.98:.68));}
        if(y>=tg){gf=Math.min(1,gf+(y<=tg+1?.98:.68));}
        if(y>=tb){bf=Math.min(1,bf+(y<=tb+1?1:.72));}
        const oi=(y*W+x)*4; out[oi]=rf*255; out[oi+1]=gf*255; out[oi+2]=bf*255; out[oi+3]=Math.max(rf,gf,bf)>0?255:0;
      }
    }
    sctx.putImageData(img,0,0); drawGraticule(W,H);
  }else if(scopeMode===2){
    const acc=new Float32Array(W*H);
    for(let sy=0;sy<sh;sy++) for(let sx=0;sx<sw;sx++){
      const i=(sy*sw+sx)*4, y=(54*px[i]+183*px[i+1]+19*px[i+2])>>8;
      const ox=(sx*W/sw)|0, oy=H-1-((y*(H-1)/255)|0);
      acc[oy*W+ox]++;
    }
    const den=Math.log(17);
    for(let y=0;y<H;y++) for(let x=0;x<W;x++){
      const d=acc[y*W+x]+(acc[Math.max(0,y-1)*W+x]+acc[Math.min(H-1,y+1)*W+x])*.28;
      if(d<.05) continue;
      const nm=Math.min(1,Math.log(1+d*2.4)/den), core=nm>.5?Math.pow((nm-.5)/.5,1.3):0, it=Math.pow(nm,.78);
      const bR=y<=5?1:(y<=13?1:.14), bG=y<=5?.22:(y<=13?.82:.96), bB=y<=5?.18:(y<=13?.16:.52);
      const oi=(y*W+x)*4;
      out[oi]=Math.min(255,(bR*it+(1-bR)*core*.9)*255); out[oi+1]=Math.min(255,(bG*it+(1-bG)*core*.9)*255); out[oi+2]=Math.min(255,(bB*it+(1-bB)*core*.9)*255); out[oi+3]=255;
    }
    sctx.putImageData(img,0,0); drawGraticule(W,H);
  }else if(scopeMode===3){
    const pw=78, gap=3;
    const aR=new Float32Array(pw*H),aG=new Float32Array(pw*H),aB=new Float32Array(pw*H);
    for(let sy=0;sy<sh;sy++) for(let sx=0;sx<sw;sx++){
      const i=(sy*sw+sx)*4, cx=(sx*pw/sw)|0;
      aR[(H-1-((px[i]*(H-1)/255)|0))*pw+cx]++;
      aG[(H-1-((px[i+1]*(H-1)/255)|0))*pw+cx]++;
      aB[(H-1-((px[i+2]*(H-1)/255)|0))*pw+cx]++;
    }
    const den=Math.log(22);
    [[aR,0,1,.16,.16],[aG,pw+gap,.14,.98,.38],[aB,(pw+gap)*2,.18,.54,1]].forEach(([a,xo,bR,bG,bB])=>{
      for(let y=0;y<H;y++) for(let x=0;x<pw;x++){
        const d=a[y*pw+x]+(a[Math.max(0,y-1)*pw+x]+a[Math.min(H-1,y+1)*pw+x])*.28;
        if(d<.05) continue;
        const nm=Math.min(1,Math.log(1+d*2.1)/den), core=nm>.52?Math.pow((nm-.52)/.48,1.35):0, it=Math.pow(nm,.78);
        const oi=(y*W+xo+x)*4;
        out[oi]=Math.min(255,(bR*it+(1-bR)*core*.88)*255); out[oi+1]=Math.min(255,(bG*it+(1-bG)*core*.88)*255); out[oi+2]=Math.min(255,(bB*it+(1-bB)*core*.88)*255); out[oi+3]=255;
      }
    });
    sctx.putImageData(img,0,0); drawGraticule(W,H);
    sctx.strokeStyle='rgba(255,255,255,.18)'; sctx.beginPath(); sctx.moveTo(pw+1,0); sctx.lineTo(pw+1,H); sctx.moveTo(pw*2+4,0); sctx.lineTo(pw*2+4,H); sctx.stroke();
  }else if(scopeMode===4){
    const cx=W/2, cy=H/2, rad=H*.45, acc=new Float32Array(W*H), rS=new Float32Array(W*H), gS=new Float32Array(W*H), bS=new Float32Array(W*H);
    for(let i=0;i<px.length;i+=4){
      const r=px[i]/255,g=px[i+1]/255,b=px[i+2]/255;
      const cb=-.1146*r-.3854*g+.5*b, cr=.5*r-.4542*g-.0458*b;
      const x=Math.round(cx+cb*2*rad), y=Math.round(cy-cr*2*rad);
      if(x>0&&x<W-1&&y>0&&y<H-1){ const k=y*W+x; acc[k]++; rS[k]+=r; gS[k]+=g; bS[k]+=b; }
    }
    const den=Math.log(26);
    for(let k=0;k<W*H;k++){
      const d=acc[k]; if(!d) continue;
      const nm=Math.min(1,Math.log(1+d*2.2)/den), m=Math.max(.05,rS[k]/d,gS[k]/d,bS[k]/d);
      const oi=k*4; out[oi]=Math.min(255,(rS[k]/d/m)*(.5+.5*nm)*255); out[oi+1]=Math.min(255,(gS[k]/d/m)*(.5+.5*nm)*255); out[oi+2]=Math.min(255,(bS[k]/d/m)*(.5+.5*nm)*255); out[oi+3]=255;
    }
    sctx.putImageData(img,0,0);
    sctx.strokeStyle='rgba(255,255,255,.22)'; sctx.beginPath(); sctx.arc(cx,cy,rad,0,Math.PI*2); sctx.stroke();
    sctx.strokeStyle='rgba(249,115,22,.6)'; sctx.beginPath(); sctx.moveTo(cx,cy); sctx.lineTo(cx+Math.cos(123*Math.PI/180)*rad,cy-Math.sin(123*Math.PI/180)*rad); sctx.stroke();
  }
}
async function poll(){
  try{
    const r=await fetch('/status'); state=await r.json();
    document.getElementById('tally').classList.toggle('on',!!state.recording);
    document.getElementById('recBtn').classList.toggle('rec',!!state.recording);
    document.getElementById('vRes').textContent=`${state.width}×${state.height}`;
    document.getElementById('vFps').textContent=state.fps||24;
    const sh=state.exposure_us>0?`1/${Math.max(1,Math.round(1e6/state.exposure_us))}s`:'AUTO';
    document.getElementById('vShut').textContent=sh;
    document.getElementById('vIso').textContent=Math.round((state.analogue_gain||1)*100);
    document.getElementById('vWb').textContent=`${state.colour_temperature_k||5000}K`;
    document.getElementById('vLens').textContent=state.lens||'16mm f/1.4';
    document.getElementById('vCodec').textContent=state.codec||'AN03';
    const f=state.recorded_frames||0, fps=state.fps||24;
    const hh=String(Math.floor(f/(fps*3600))).padStart(2,'0'), mm=String(Math.floor(f/(fps*60))%60).padStart(2,'0'), ss=String(Math.floor(f/fps)%60).padStart(2,'0'), ff=String(f%fps).padStart(2,'0');
    const tc=document.getElementById('vTc'); tc.textContent=`${hh}:${mm}:${ss}:${ff}`; tc.classList.toggle('rec',!!state.recording);
    const gb=((state.disk_free_bytes||0)/1073741824).toFixed(1), mins=Math.round(state.est_minutes_remaining||0);
    document.getElementById('vSsd').innerHTML=`${gb} GB<br>~${mins}m`;
    document.getElementById('rZoom').classList.toggle('act',!!state.focus_zoom);
    document.getElementById('zoomBadge').style.display=state.focus_zoom?'block':'none';
    document.getElementById('aPeak').classList.toggle('act',!!state.peaking);
    document.getElementById('aFalse').classList.toggle('act',!!state.false_color);
    document.getElementById('aZebra').classList.toggle('act',!!state.zebras);
    document.getElementById('aEttr').classList.toggle('act',!!state.ettr);
    if(state.ettr_hint && state.ettr_hint!==lastEttrHint){ lastEttrHint=state.ettr_hint; showToast(state.ettr_hint); }
    if(state.focus_zones && state.focus_zones.length===5){
      const z=state.focus_zones, cm=Math.max(.5,z[0],z[1],z[3],z[4]);
      for(let i=0;i<5;i++){
        document.getElementById('zv'+i).textContent=z[i].toFixed(1);
        document.getElementById('zb'+i).style.borderColor=(i===2||z[i]>=.72*cm)?'#22c55e':'#f97316';
      }
    }
    if(scopeMode===0) renderScope();
  }catch(e){}
}
setInterval(poll,320); setInterval(()=>{ if(scopeMode>0) renderScope(); },110);
poll(); loadTakes(); setTimeout(drawGuides,300);
vf.addEventListener('load',drawGuides);
let lastTap=0;
document.getElementById('stage').addEventListener('click',()=>{
  const now=Date.now();
  if(now-lastTap<300){ ctrl('zoom',state.focus_zoom?0:1); }
  else if(activeDrawer){ toggleDrawer(''); }
  lastTap=now;
});
document.addEventListener('keydown',e=>{
  if(e.code==='Space'){ e.preventDefault(); toggleRec(); }
  else if(e.key==='z'||e.key==='Z') ctrl('zoom',state.focus_zoom?0:1);
  else if(e.key==='l'||e.key==='L'){ lookBypass=!lookBypass; applyLookCss(); showToast(lookBypass?'LUT BYPASSED':'LUT ACTIVE'); }
  else if(e.key==='h'||e.key==='H') toggleHud();
  else if(e.key==='Escape'&&activeDrawer) toggleDrawer('');
});
function reconnectStream(){ vf.src='/stream.mjpg?t='+Date.now(); }
vf.addEventListener('error',()=>setTimeout(reconnectStream,600));
document.addEventListener('visibilitychange',()=>{ if(!document.hidden) reconnectStream(); });
</script></body></html>)HTML";

struct MonitorState {
    std::mutex vf_mu;
    std::condition_variable vf_cv;
    std::vector<uint8_t> raw_vf;
    uint32_t vf_width = 640, vf_height = 480, vf_stride = 2560;
    std::string vf_format;
    uint64_t vf_seq = 0;

    std::mutex jpeg_mu;
    std::condition_variable jpeg_cv;
    std::vector<uint8_t> latest_jpeg;
    uint64_t jpeg_seq = 0;
    uint32_t hist_r[32]{}, hist_g[32]{}, hist_b[32]{};
    uint8_t wf_min[32]{}, wf_avg[32]{}, wf_max[32]{};
    float focus_score = 0.0f;
    float focus_zones[5]{}; /* 0=TL, 1=TR, 2=Center, 3=BL, 4=BR */
    float focus_balance = 0.0f;

    std::atomic<bool> focus_zoom{false};
    std::atomic<bool> peaking{true};
    std::atomic<bool> false_color{false};
    std::atomic<int> view_mode{0}; /* 0=filmic, 1=logc, 2=rec709 */
    std::atomic<uint32_t> target_fps{24};
    std::atomic<uint32_t> reconfig_width{0};
    std::atomic<uint32_t> reconfig_height{0};
    std::atomic<int32_t> manual_wb_k{0}; /* 0 = AWB/Lock, >0 = manual Kelvin (2500..9000) */
    std::atomic<bool> psf_intent{true};
    std::string active_look_id = "filmic";
    std::string lens_name = "16mm f/1.4";
    std::string lens_fstop = "1.4";
    std::atomic<bool> zebras{false};
    std::atomic<bool> awb_locked{false};
    std::atomic<bool> ettr_highlight_safe{false};
    std::atomic<bool> ettr_request_lock{false};
    std::atomic<float> raw_highlight_pct{0.0f};
    std::string ettr_hint;
    std::atomic<bool> cinepi_redis_connected{false};
    std::atomic<uint32_t> manual_shutter_us{0};
    std::atomic<int32_t> manual_gain_x100{0};
    std::atomic<bool> controls_dirty{false};

    std::atomic<bool> want_record{false};
    std::atomic<bool> is_recording{false};
    std::atomic<bool> quit{false};

    std::mutex ctrl_mu;
    std::string codec_str = "AN03";
    std::atomic<uint32_t> caq_mode{GPR_AN03_CAQ_OFF};
    std::string current_clip_name;
    uint32_t take_index = 0;
};

static void encode_viewfinder_worker(MonitorState *mon) {
    uint64_t last_seen = 0;
    std::vector<uint8_t> local_vf;
    std::vector<uint8_t> rgb;
    std::vector<uint8_t> luma;
    std::vector<uint8_t> jpeg_buf;
    jpeg_buf.reserve(96 * 1024);

    /* Precomputed sRGB->linear and Filmic/LogC3 viewing LUTs for the live :8080 monitor */
    float srgb_lin[256];
    uint8_t filmic_lut[256];
    uint8_t logc_lut[256];
    for (int i = 0; i < 256; ++i) {
        float x = (float)i / 255.0f;
        float lin = (x <= 0.04045f) ? (x / 12.92f) : std::pow((x + 0.055f) / 1.055f, 2.4f);
        srgb_lin[i] = lin;
        /* Cinema soft-knee rational highlight shoulder (knee=0.25, +6 stops smooth headroom) -> Rec.709 */
        float xf = lin;
        if (xf > 0.25f) {
            float over = xf - 0.25f;
            xf = 0.25f + 0.75f * (over / (over + 0.75f));
        }
        float of = (xf < 0.018f) ? (4.5f * xf) : (1.099f * std::pow(xf, 0.45f) - 0.099f);
        filmic_lut[i] = (uint8_t)std::min(255, std::max(0, (int)std::lround(of * 255.0f)));
        /* ARRI LogC3 EI 800 viewing curve */
        float ol = (lin > 0.010591f) ? (0.247190f * std::log10(5.555556f * lin + 0.052272f) + 0.385537f)
                                     : (5.367655f * lin + 0.092809f);
        logc_lut[i] = (uint8_t)std::min(255, std::max(0, (int)std::lround(ol * 255.0f)));
    }

    while (!mon->quit.load()) {
        uint32_t w = 0, h = 0, stride = 0;
        std::string fmt;
        {
            std::unique_lock<std::mutex> lk(mon->vf_mu);
            mon->vf_cv.wait_for(lk, std::chrono::milliseconds(100),
                                [&] { return mon->quit.load() || mon->vf_seq > last_seen; });
            if (mon->quit.load()) break;
            if (mon->vf_seq == last_seen || mon->raw_vf.empty()) continue;
            last_seen = mon->vf_seq;
            w = mon->vf_width;
            h = mon->vf_height;
            stride = mon->vf_stride;
            fmt = mon->vf_format;
            local_vf = mon->raw_vf;
        }

        rgb.resize((size_t)w * h * 3);
        luma.resize((size_t)w * h);
        uint32_t hr[32]{}, hg[32]{}, hb[32]{};
        bool is_rgb888 = (fmt == "RGB888");
        bool is_bgr888 = (fmt == "BGR888");
        bool is_bgrx = (fmt == "BGRX8888" || fmt == "BGRA8888");

        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t *src = local_vf.data() + (size_t)y * stride;
            uint8_t *dst = rgb.data() + (size_t)y * w * 3;
            uint8_t *lum = luma.data() + (size_t)y * w;
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t r = 0, g = 0, b = 0;
                if (is_rgb888) {
                    r = src[x * 3 + 0]; g = src[x * 3 + 1]; b = src[x * 3 + 2];
                } else if (is_bgr888) {
                    b = src[x * 3 + 0]; g = src[x * 3 + 1]; r = src[x * 3 + 2];
                } else if (is_bgrx) {
                    r = src[x * 4 + 1]; g = src[x * 4 + 2]; b = src[x * 4 + 3];
                } else {
                    /* Default DRM XRGB8888 / ARGB8888 little-endian: [B, G, R, X] */
                    b = src[x * 4 + 0]; g = src[x * 4 + 1]; r = src[x * 4 + 2];
                }
                hr[r >> 3]++; hg[g >> 3]++; hb[b >> 3]++;
                uint8_t yy = (uint8_t)((77U * r + 150U * g + 29U * b) >> 8);
                lum[x] = yy;
                const int vm = mon->view_mode.load(std::memory_order_relaxed);
                if (vm == 0) {
                    /* Filmic highlight roll-off + gentle highlight desaturation */
                    uint8_t fr = filmic_lut[r], fg = filmic_lut[g], fb = filmic_lut[b];
                    if (yy > 192U) {
                        int d = (int)(yy - 192U);
                        int fy = (77 * fr + 150 * fg + 29 * fb) >> 8;
                        fr = (uint8_t)(fr + ((fy - (int)fr) * d) / 160);
                        fg = (uint8_t)(fg + ((fy - (int)fg) * d) / 160);
                        fb = (uint8_t)(fb + ((fy - (int)fb) * d) / 160);
                    }
                    dst[x * 3 + 0] = fr;
                    dst[x * 3 + 1] = fg;
                    dst[x * 3 + 2] = fb;
                } else if (vm == 1) {
                    dst[x * 3 + 0] = logc_lut[r];
                    dst[x * 3 + 1] = logc_lut[g];
                    dst[x * 3 + 2] = logc_lut[b];
                } else {
                    dst[x * 3 + 0] = r;
                    dst[x * 3 + 1] = g;
                    dst[x * 3 + 2] = b;
                }
            }
        }

        /* Compute Sobel focus sharpness in center 50% ROI + 5 alignment zones + 32-col luma waveform + overlays. */
        bool do_peak = mon->peaking.load();
        bool do_fc = mon->false_color.load();
        bool do_zebra = mon->zebras.load();
        uint64_t grad_sum = 0, grad_cnt = 0;
        uint32_t x0 = w / 4, x1 = (w * 3) / 4, y0 = h / 4, y1 = (h * 3) / 4;
        const uint32_t zxL0 = (w * 6U) / 100U, zxL1 = (w * 32U) / 100U;
        const uint32_t zxR0 = (w * 68U) / 100U, zxR1 = (w * 94U) / 100U;
        const uint32_t zxC0 = (w * 35U) / 100U, zxC1 = (w * 65U) / 100U;
        const uint32_t zyT0 = (h * 6U) / 100U, zyT1 = (h * 32U) / 100U;
        const uint32_t zyB0 = (h * 68U) / 100U, zyB1 = (h * 94U) / 100U;
        const uint32_t zyC0 = (h * 35U) / 100U, zyC1 = (h * 65U) / 100U;
        uint64_t z_sum[5]{}, z_cnt[5]{};
        uint8_t wf_lo[32], wf_hi[32]{};
        uint64_t wf_sum[32]{}, wf_cnt[32]{};
        std::memset(wf_lo, 255, sizeof(wf_lo));

        for (uint32_t y = 1; y + 1 < h; ++y) {
            const uint8_t *lm1 = luma.data() + (size_t)(y - 1) * w;
            const uint8_t *l0  = luma.data() + (size_t)y * w;
            const uint8_t *lp1 = luma.data() + (size_t)(y + 1) * w;
            uint8_t *dst = rgb.data() + (size_t)y * w * 3;
            const bool in_yT = (y >= zyT0 && y < zyT1);
            const bool in_yB = (y >= zyB0 && y < zyB1);
            const bool in_yC = (y >= zyC0 && y < zyC1);
            for (uint32_t x = 1; x + 1 < w; ++x) {
                uint8_t lv = l0[x];
                if ((y & 3U) == 0U && (x & 1U) == 0U) {
                    uint32_t bin = (x * 32U) / std::max(1U, w);
                    if (bin > 31U) bin = 31U;
                    if (lv < wf_lo[bin]) wf_lo[bin] = lv;
                    if (lv > wf_hi[bin]) wf_hi[bin] = lv;
                    wf_sum[bin] += lv;
                    wf_cnt[bin]++;
                }
                int gx = (int)lm1[x + 1] + 2 * (int)l0[x + 1] + (int)lp1[x + 1]
                       - (int)lm1[x - 1] - 2 * (int)l0[x - 1] - (int)lp1[x - 1];
                int gy = (int)lp1[x - 1] + 2 * (int)lp1[x] + (int)lp1[x + 1]
                       - (int)lm1[x - 1] - 2 * (int)lm1[x] - (int)lm1[x + 1];
                int mag = std::abs(gx) + std::abs(gy);
                if (x >= x0 && x < x1 && y >= y0 && y < y1) {
                    grad_sum += (uint64_t)mag;
                    grad_cnt++;
                }
                if (in_yT) {
                    if (x >= zxL0 && x < zxL1) { z_sum[0] += (uint64_t)mag; z_cnt[0]++; }
                    else if (x >= zxR0 && x < zxR1) { z_sum[1] += (uint64_t)mag; z_cnt[1]++; }
                } else if (in_yC) {
                    if (x >= zxC0 && x < zxC1) { z_sum[2] += (uint64_t)mag; z_cnt[2]++; }
                } else if (in_yB) {
                    if (x >= zxL0 && x < zxL1) { z_sum[3] += (uint64_t)mag; z_cnt[3]++; }
                    else if (x >= zxR0 && x < zxR1) { z_sum[4] += (uint64_t)mag; z_cnt[4]++; }
                }
                if (do_fc) {
                    /* ARRI / SmallHD style IRE False Color exposure map */
                    if (lv <= 10) { dst[x * 3] = 148; dst[x * 3 + 1] = 0; dst[x * 3 + 2] = 211; }
                    else if (lv <= 30) { dst[x * 3] = 30; dst[x * 3 + 1] = 90; dst[x * 3 + 2] = 240; }
                    else if (lv >= 102 && lv <= 122) { dst[x * 3] = 34; dst[x * 3 + 1] = 197; dst[x * 3 + 2] = 94; }
                    else if (lv >= 133 && lv <= 156) { dst[x * 3] = 244; dst[x * 3 + 1] = 114; dst[x * 3 + 2] = 182; }
                    else if (lv >= 217 && lv <= 244) { dst[x * 3] = 250; dst[x * 3 + 1] = 204; dst[x * 3 + 2] = 21; }
                    else if (lv >= 245) { dst[x * 3] = 239; dst[x * 3 + 1] = 35; dst[x * 3 + 2] = 35; }
                    else { dst[x * 3] = lv; dst[x * 3 + 1] = lv; dst[x * 3 + 2] = lv; }
                } else if (do_zebra && (dst[x * 3] >= 245 || dst[x * 3 + 1] >= 245 || dst[x * 3 + 2] >= 245)) {
                    if (((x + y) & 7U) < 4U) {
                        dst[x * 3 + 0] = 255; dst[x * 3 + 1] = 32; dst[x * 3 + 2] = 32;
                    }
                } else if (do_peak && mag >= 88) {
                    /* High-contrast cyan/green focus peaking */
                    dst[x * 3 + 0] = 0;
                    dst[x * 3 + 1] = 255;
                    dst[x * 3 + 2] = (mag >= 160) ? 255 : 96;
                }
            }
        }

        jpeg_buf.clear();
        bool encoded_ok = false;
#ifdef GPR_HAVE_TURBOJPEG
        {
            static thread_local tjhandle tj = tjInitCompress();
            if (tj) {
                unsigned char *tj_out = nullptr;
                unsigned long tj_size = 0;
                if (tjCompress2(tj, rgb.data(), (int)w, (int)w * 3, (int)h,
                                TJPF_RGB, &tj_out, &tj_size, TJSAMP_420, 82,
                                TJFLAG_FASTDCT) == 0 && tj_out && tj_size > 0) {
                    jpeg_buf.assign(tj_out, tj_out + tj_size);
                    encoded_ok = true;
                }
                if (tj_out) tjFree(tj_out);
            }
        }
#endif
        if (!encoded_ok) {
            encoded_ok = tje_encode_with_func(tje_append_vec, &jpeg_buf, 2, (int)w, (int)h, 3, rgb.data()) != 0;
        }
        if (encoded_ok) {
            std::lock_guard<std::mutex> lk(mon->jpeg_mu);
            mon->latest_jpeg = jpeg_buf;
            mon->jpeg_seq++;
            mon->focus_score = grad_cnt ? (float)((double)grad_sum / (double)grad_cnt) : 0.0f;
            for (int zi = 0; zi < 5; ++zi) {
                mon->focus_zones[zi] = z_cnt[zi] ? (float)((double)z_sum[zi] / (double)z_cnt[zi]) : 0.0f;
            }
            float c_min = std::min(std::min(mon->focus_zones[0], mon->focus_zones[1]),
                                   std::min(mon->focus_zones[3], mon->focus_zones[4]));
            float c_max = std::max(std::max(mon->focus_zones[0], mon->focus_zones[1]),
                                   std::max(mon->focus_zones[3], mon->focus_zones[4]));
            mon->focus_balance = (c_max > 0.5f) ? std::min(1.0f, c_min / c_max) : 1.0f;
            std::memcpy(mon->hist_r, hr, sizeof(hr));
            std::memcpy(mon->hist_g, hg, sizeof(hg));
            std::memcpy(mon->hist_b, hb, sizeof(hb));
            for (int b = 0; b < 32; ++b) {
                mon->wf_min[b] = wf_cnt[b] ? wf_lo[b] : 0;
                mon->wf_max[b] = wf_cnt[b] ? wf_hi[b] : 0;
                mon->wf_avg[b] = wf_cnt[b] ? (uint8_t)(wf_sum[b] / wf_cnt[b]) : 0;
            }
            mon->jpeg_cv.notify_all();
        }
    }
}

static bool send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    while (len > 0) {
        ssize_t n = ::send(fd, p, len, MSG_NOSIGNAL);
        if (n <= 0) return false;
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static std::string query_param(const std::string &q, const std::string &key) {
    std::string pat = key + "=";
    size_t pos = 0;
    while ((pos = q.find(pat, pos)) != std::string::npos) {
        if (pos == 0 || q[pos - 1] == '?' || q[pos - 1] == '&') {
            size_t v0 = pos + pat.size();
            size_t v1 = q.find_first_of("& \r\n", v0);
            return q.substr(v0, (v1 == std::string::npos) ? std::string::npos : (v1 - v0));
        }
        pos += pat.size();
    }
    return "";
}

/* Zero-dependency POSIX TCP Redis RESP client for CinePi (cinepi-controller GPIO / Rotary / I2C OLED sync). */
struct CinePiRedisClient {
    int fd = -1;
    std::string rx_buf;

    ~CinePiRedisClient() { disconnect(); }

    void disconnect() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        rx_buf.clear();
    }

    bool connect_endpoint(const std::string &ep) {
        disconnect();
        std::string host = "127.0.0.1";
        uint16_t port = 6379;
        auto col = ep.find(':');
        if (col == std::string::npos) {
            if (!ep.empty() && ep != "1" && ep != "on") host = ep;
        } else {
            if (col > 0) host = ep.substr(0, col);
            unsigned long p = std::strtoul(ep.c_str() + col + 1, nullptr, 10);
            if (p > 0 && p <= 65535) port = (uint16_t)p;
        }
        int s = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) return false;
        struct timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 350000;
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
            ::close(s);
            return false;
        }
        if (::connect(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            ::close(s);
            return false;
        }
        fd = s;
        return true;
    }

    bool read_line(std::string *out) {
        while (true) {
            auto crlf = rx_buf.find("\r\n");
            if (crlf != std::string::npos) {
                *out = rx_buf.substr(0, crlf);
                rx_buf.erase(0, crlf + 2);
                return true;
            }
            char tmp[512];
            ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) {
                disconnect();
                return false;
            }
            rx_buf.append(tmp, (size_t)n);
            if (rx_buf.size() > 65536) {
                disconnect();
                return false;
            }
        }
    }

    bool read_exact(size_t n, std::string *out) {
        while (rx_buf.size() < n) {
            char tmp[512];
            ssize_t r = ::recv(fd, tmp, sizeof(tmp), 0);
            if (r <= 0) {
                disconnect();
                return false;
            }
            rx_buf.append(tmp, (size_t)r);
        }
        *out = rx_buf.substr(0, n);
        rx_buf.erase(0, n);
        return true;
    }

    bool get(const std::string &key, std::string *val_out, bool *exists_out = nullptr) {
        if (fd < 0) return false;
        std::string cmd = "*2\r\n$3\r\nGET\r\n$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
        if (!send_all(fd, cmd.data(), cmd.size())) {
            disconnect();
            return false;
        }
        std::string hdr;
        if (!read_line(&hdr) || hdr.empty()) return false;
        if (hdr[0] == '$') {
            long len = std::strtol(hdr.c_str() + 1, nullptr, 10);
            if (len < 0) {
                if (exists_out) *exists_out = false;
                val_out->clear();
                return true;
            }
            std::string payload;
            if (!read_exact((size_t)len + 2, &payload)) return false;
            payload.resize((size_t)len);
            *val_out = payload;
            if (exists_out) *exists_out = true;
            return true;
        }
        disconnect();
        return false;
    }

    bool set(const std::string &key, const std::string &val) {
        if (fd < 0) return false;
        std::string cmd = "*3\r\n$3\r\nSET\r\n$" + std::to_string(key.size()) + "\r\n" + key + "\r\n$" +
                          std::to_string(val.size()) + "\r\n" + val + "\r\n";
        if (!send_all(fd, cmd.data(), cmd.size())) {
            disconnect();
            return false;
        }
        std::string hdr;
        if (!read_line(&hdr) || hdr.empty() || hdr[0] != '+') {
            disconnect();
            return false;
        }
        return true;
    }
};

} // namespace

int main(int argc, char **argv) {
    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    const char *output_path = nullptr;
    const char *output_dir = nullptr;
    const char *codec_arg = "an03";
    const char *clip_meta_path = nullptr;
    const char *camera_profile_path = nullptr;
    const char *audio_device = "";
    const char *cinepi_redis_ep = "";
    uint32_t target_frames = 120;
    uint32_t warmup_frames = 15;
    uint32_t fps = 24;
    uint32_t quality = 3;
    uint32_t queue_depth = 12;
    uint32_t req_width = 0, req_height = 0;
    uint32_t shutter_us = 0;
    float manual_gain = 0.0f;
    bool prefer_12bit = true;
    bool live_daemon = false;
    bool embed_lens_shading = true;
    uint16_t http_port = 0;
    NoiseCalibrationOverrides noise_ov{};

    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--output") && i + 1 < argc) output_path = argv[++i];
        else if (!std::strcmp(argv[i], "--output-dir") && i + 1 < argc) output_dir = argv[++i];
        else if (!std::strcmp(argv[i], "--codec") && i + 1 < argc) codec_arg = argv[++i];
        else if (!std::strcmp(argv[i], "--clip-metadata") && i + 1 < argc) clip_meta_path = argv[++i];
        else if (!std::strcmp(argv[i], "--camera-profile") && i + 1 < argc) camera_profile_path = argv[++i];
        else if (!std::strcmp(argv[i], "--audio-device") && i + 1 < argc) audio_device = argv[++i];
        else if (!std::strcmp(argv[i], "--cinepi-redis") && i + 1 < argc) cinepi_redis_ep = argv[++i];
        else if (!std::strcmp(argv[i], "--width") && i + 1 < argc) req_width = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--height") && i + 1 < argc) req_height = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) target_frames = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--warmup-frames") && i + 1 < argc) warmup_frames = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--fps") && i + 1 < argc) fps = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--quality") && i + 1 < argc) quality = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--queue") && i + 1 < argc) queue_depth = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--shutter-us") && i + 1 < argc) shutter_us = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--gain") && i + 1 < argc) manual_gain = std::strtof(argv[++i], nullptr);
        else if (!std::strcmp(argv[i], "--step-sigma") && i + 1 < argc) noise_ov.step_sigma = std::strtof(argv[++i], nullptr);
        else if (!std::strcmp(argv[i], "--caq") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!std::strcmp(m, "off") || !std::strcmp(m, "0")) noise_ov.caq_mode = GPR_AN03_CAQ_OFF;
            else if (!std::strcmp(m, "medium") || !std::strcmp(m, "med") || !std::strcmp(m, "1")) noise_ov.caq_mode = GPR_AN03_CAQ_MEDIUM;
            else if (!std::strcmp(m, "high") || !std::strcmp(m, "420") || !std::strcmp(m, "2")) noise_ov.caq_mode = GPR_AN03_CAQ_HIGH;
        }
        else if (!std::strcmp(argv[i], "--noise-alpha-1x") && i + 1 < argc) noise_ov.alpha_per_gain = std::strtof(argv[++i], nullptr);
        else if (!std::strcmp(argv[i], "--noise-read-slope") && i + 1 < argc) noise_ov.read_slope = std::strtof(argv[++i], nullptr);
        else if (!std::strcmp(argv[i], "--noise-read-int") && i + 1 < argc) noise_ov.read_intercept = std::strtof(argv[++i], nullptr);
        else if (!std::strcmp(argv[i], "--http-port") && i + 1 < argc) http_port = (uint16_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--live")) live_daemon = true;
        else if (!std::strcmp(argv[i], "--no-lens-shading")) embed_lens_shading = false;
        else if (!std::strcmp(argv[i], "--prefer-16bit")) prefer_12bit = false;
        else if (!std::strcmp(argv[i], "--help")) {
            std::printf(
                "usage: gpr_libcamera_app (--output clip.gvid | --live --output-dir /mnt/ssd/takes --http-port 8080)\n"
                "  [--codec an03|an02|an01|vc5|bl01] [--width W --height H] [--frames 120] [--warmup-frames 15]\n"
                "  [--fps 24] [--quality 3] [--queue 12] [--shutter-us 0] [--gain 0.0]\n"
                "  [--camera-profile imx477_16mm_profile.json] [--cinepi-redis 127.0.0.1:6379]\n"
                "  [--step-sigma 0.50] [--no-lens-shading] [--audio-device plughw:1,0] [--prefer-16bit]\n");
            return 0;
        }
    }

    auto parse_codec = [](const std::string &s, char out4[4]) -> bool {
        if (s == "bl01" || s == "BL01") { std::memcpy(out4, "BL01", 4); return true; }
        if (s == "an01" || s == "AN01") { std::memcpy(out4, "AN01", 4); return true; }
        if (s == "an02" || s == "AN02") { std::memcpy(out4, "AN02", 4); return true; }
        if (s == "an03" || s == "AN03") { std::memcpy(out4, "AN03", 4); return true; }
        if (s == "vc5"  || s == "VC5")  { std::memcpy(out4, "VC5\0", 4); return true; }
        return false;
    };

    char initial_codec[4]{};
    if (!parse_codec(codec_arg, initial_codec)) {
        std::fprintf(stderr, "gpr_libcamera_app: unsupported --codec %s (use vc5, an01, an02, an03, or bl01)\n", codec_arg);
        return 1;
    }
    if (live_daemon && http_port == 0) http_port = 8080;
    if ((!live_daemon && (!output_path || target_frames == 0)) ||
        (live_daemon && !output_dir) || fps == 0) {
        std::fprintf(stderr, "gpr_libcamera_app: provide --output clip.gvid (or --live --output-dir DIR) and --fps > 0\n");
        return 1;
    }
    if (live_daemon) ::mkdir(output_dir, 0755);

    auto cm = std::make_unique<libcamera::CameraManager>();
    if (cm->start() != 0) {
        std::fprintf(stderr, "gpr_libcamera_app: failed to start libcamera CameraManager\n");
        return 1;
    }
    if (cm->cameras().empty()) {
        std::fprintf(stderr, "gpr_libcamera_app: no cameras enumerated by libcamera\n");
        cm->stop();
        return 2;
    }

    std::shared_ptr<libcamera::Camera> camera = cm->cameras()[0];
    if (camera->acquire() != 0) {
        std::fprintf(stderr, "gpr_libcamera_app: failed to acquire camera %s\n", camera->id().c_str());
        camera.reset();
        cm->stop();
        return 1;
    }

    auto config = camera->generateConfiguration({
        libcamera::StreamRole::Raw,
        libcamera::StreamRole::Viewfinder
    });
    if (!config || config->empty()) {
        std::fprintf(stderr, "gpr_libcamera_app: camera does not expose Raw+Viewfinder stream roles\n");
        camera->release();
        camera.reset();
        cm->stop();
        return 1;
    }

    libcamera::StreamConfiguration &stream_cfg = config->at(0);
    if (config->size() > 1) {
        config->at(1).size = { 640, 480 };
        config->at(1).bufferCount = 6;
    }
    stream_cfg.bufferCount = 6;
    if (req_width > 0 && req_height > 0) {
        stream_cfg.size.width = req_width;
        stream_cfg.size.height = req_height;
    }

    uint32_t native_sensor_bits = 0;
    for (const auto &pf : stream_cfg.formats().pixelformats()) {
        const std::string s = pf.toString();
        if (s.find("16") != std::string::npos && native_sensor_bits < 16) native_sensor_bits = 16;
        else if (s.find("14") != std::string::npos && native_sensor_bits < 14) native_sensor_bits = 14;
        else if (s.find("12") != std::string::npos && native_sensor_bits < 12) native_sensor_bits = 12;
        else if (s.find("10") != std::string::npos && native_sensor_bits < 10) native_sensor_bits = 10;
    }
    if (native_sensor_bits == 0) native_sensor_bits = 12;

    RawFormatMap mapped{};
    bool found_fmt = false;
    auto try_pick = [&](bool want_12) {
        for (const auto &cand : kFormatTable) {
            if (want_12 && cand.sample_bits != 12) continue;
            if (!want_12 && cand.sample_bits == 12) continue;
            stream_cfg.pixelFormat = cand.fmt;
            if (req_width > 0 && req_height > 0) {
                stream_cfg.size.width = req_width;
                stream_cfg.size.height = req_height;
            }
            config->validate();
            if (map_pixel_format(stream_cfg.pixelFormat, &mapped)) {
                found_fmt = true;
                return;
            }
        }
    };
    try_pick(prefer_12bit);
    if (!found_fmt) try_pick(!prefer_12bit);

    if (!found_fmt || camera->configure(config.get()) != 0) {
        std::fprintf(stderr, "gpr_libcamera_app: failed to configure uncompressed Bayer stream\n");
        config.reset();
        camera->release();
        camera.reset();
        cm->stop();
        return 1;
    }

    const bool shift_16_to_12 = (prefer_12bit && mapped.sample_bits == 16 && native_sensor_bits == 12);
    const uint32_t output_sample_bits = shift_16_to_12 ? 12U : mapped.sample_bits;
    const uint32_t raw_width = stream_cfg.size.width;
    const uint32_t raw_height = stream_cfg.size.height;
    const uint32_t raw_stride = stream_cfg.stride;
    const std::string camera_id_str = camera->id();
    const std::string negotiated_pf_str = stream_cfg.pixelFormat.toString();

    std::string user_clip_meta;
    if (clip_meta_path) {
        FILE *mf = std::fopen(clip_meta_path, "rb");
        if (mf) {
            std::fseek(mf, 0, SEEK_END);
            long sz = std::ftell(mf);
            std::fseek(mf, 0, SEEK_SET);
            if (sz > 0 && sz <= GPR_GVID_METADATA_LIMIT) {
                user_clip_meta.resize((size_t)sz);
                if (std::fread(&user_clip_meta[0], 1, (size_t)sz, mf) != (size_t)sz) user_clip_meta.clear();
            }
            std::fclose(mf);
        }
    }

    auto allocator = std::make_unique<libcamera::FrameBufferAllocator>(camera);
    libcamera::Stream *raw_stream = stream_cfg.stream();
    libcamera::Stream *vf_stream = (config->size() > 1) ? config->at(1).stream() : nullptr;
    if (allocator->allocate(raw_stream) < 0 || (vf_stream && allocator->allocate(vf_stream) < 0)) {
        std::fprintf(stderr, "gpr_libcamera_app: FrameBufferAllocator failed\n");
        allocator.reset();
        config.reset();
        camera->release();
        camera.reset();
        cm->stop();
        return 1;
    }

    const uint32_t vf_width = vf_stream ? config->at(1).size.width : 0;
    const uint32_t vf_height = vf_stream ? config->at(1).size.height : 0;
    const uint32_t vf_stride = vf_stream ? config->at(1).stride : 0;
    const std::string vf_pf_str = vf_stream ? config->at(1).pixelFormat.toString() : "";

    const auto &raw_bufs = allocator->buffers(raw_stream);
    size_t n_reqs = raw_bufs.size();
    if (vf_stream) n_reqs = std::min(n_reqs, allocator->buffers(vf_stream).size());
    std::vector<std::unique_ptr<libcamera::Request>> requests;
    for (size_t i = 0; i < n_reqs; ++i) {
        auto req = camera->createRequest();
        if (!req || req->addBuffer(raw_stream, raw_bufs[i].get()) < 0 ||
            (vf_stream && req->addBuffer(vf_stream, allocator->buffers(vf_stream)[i].get()) < 0)) {
            std::fprintf(stderr, "gpr_libcamera_app: failed creating request\n");
            requests.clear();
            allocator.reset();
            config.reset();
            camera->release();
            camera.reset();
            cm->stop();
            return 1;
        }
        requests.push_back(std::move(req));
    }

    MonitorState mon;
    mon.codec_str = (initial_codec[0] == 'V') ? "VC5" : std::string(initial_codec, 4);
    mon.caq_mode.store(noise_ov.caq_mode);
    mon.target_fps.store(fps);
    mon.manual_shutter_us.store(shutter_us);
    mon.manual_gain_x100.store((int32_t)std::lround(manual_gain * 100.0f));
    if (live_daemon) mon.take_index = scan_highest_take_index(output_dir);
    const std::string lens_shading_tag = embed_lens_shading
        ? build_imx477_lens_shading_tag(camera_id_str, raw_width, raw_height)
        : "";
    LoadedCameraProfile cam_prof{};
    std::string prof_try = camera_profile_path ? std::string(camera_profile_path)
        : (output_dir ? (std::string(output_dir) + "/imx477_16mm_profile.json") : "");
    if (!prof_try.empty() && load_camera_profile_json(prof_try, &cam_prof)) {
        std::fprintf(stderr, "gpr_libcamera_app: loaded calibrated camera profile '%s' (%zu extra DNG tags)\n",
                     cam_prof.name.c_str(), cam_prof.raw_tag_json_objects.size());
    }

    /* Active take state (protected by take_mu). */
    std::mutex take_mu;
    FileSink sink;
    gpr_capture *cap = nullptr;
    AudioRecorder audio_rec;
    char active_codec[4]{};
    std::memcpy(active_codec, initial_codec, 4);
    std::string active_clip_path;
    uint64_t take_accepted = 0;
    uint64_t take_overruns = 0;
    uint64_t take_first_ts_ns = 0;
    gpr_capture_stats last_stats{};
    int last_finish_rc = 0;

    auto open_take = [&](const std::string &path, const char codec4[4]) -> bool {
        FileSink new_sink;
        new_sink.fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (new_sink.fd < 0) {
            std::fprintf(stderr, "gpr_libcamera_app: failed to create %s\n", path.c_str());
            return false;
        }
        std::string look_id, lname, lfstop;
        {
            std::lock_guard<std::mutex> lk(mon.ctrl_mu);
            look_id = mon.active_look_id;
            lname = mon.lens_name;
            lfstop = mon.lens_fstop;
        }
        bool psf_en = mon.psf_intent.load();
        auto build_look_json = [](const std::string &id) -> std::string {
            const char *name = "filmic-neutral";
            const char *slope = "[1.0,1.0,1.0]";
            const char *offset = "[0.0,0.0,0.0]";
            const char *power = "[1.0,1.0,1.0]";
            double sat = 1.0;
            if (id == "2383") { name = "kodak-2383-print"; slope = "[1.04,1.01,0.96]"; offset = "[-0.01,0.0,0.012]"; power = "[1.08,1.08,1.08]"; sat = 1.12; }
            else if (id == "chrome") { name = "classic-chrome"; slope = "[1.01,1.00,0.99]"; offset = "[0.0,0.002,0.006]"; power = "[1.10,1.10,1.10]"; sat = 0.80; }
            else if (id == "eterna") { name = "eterna-soft"; slope = "[0.95,0.95,0.96]"; offset = "[0.025,0.025,0.028]"; power = "[0.96,0.96,0.96]"; sat = 0.84; }
            else if (id == "800t") { name = "night-800t"; slope = "[1.05,1.01,0.94]"; offset = "[-0.015,0.002,0.022]"; power = "[1.06,1.06,1.06]"; sat = 1.08; }
            else if (id == "trix") { name = "tri-x-400-bw"; slope = "[1.0,1.0,1.0]"; offset = "[0.0,0.0,0.0]"; power = "[1.14,1.14,1.14]"; sat = 0.0; }
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                "{\"schema\":\"gpr.look.v1\",\"name\":\"%s\",\"working_space\":\"linear_rec709\","
                "\"exposure_ev\":0.0,\"highlight_knee\":0.25,\"cdl\":{\"slope\":%s,\"offset\":%s,\"power\":%s,\"saturation\":%.3f},"
                "\"tone_curve\":{\"type\":\"filmic\",\"highlight_knee\":0.25},"
                "\"grain\":{\"enabled\":false,\"sigma\":0.0,\"seed_base\":0}}",
                name, slope, offset, power, sat);
            return std::string(buf);
        };
        std::string cmeta = user_clip_meta;
        if (cmeta.empty()) {
            cmeta = std::string("{\"camera_id\":\"") + camera_id_str +
                    "\",\"pixel_format\":\"" + negotiated_pf_str +
                    "\",\"native_sensor_bits\":" + std::to_string(native_sensor_bits) +
                    ",\"sample_bits\":" + std::to_string(output_sample_bits) +
                    ",\"width\":" + std::to_string(raw_width) +
                    ",\"height\":" + std::to_string(raw_height) +
                    ",\"adapter\":\"gpr_libcamera_app\",\"lens\":{\"name\":\"" + lname +
                    "\",\"fstop\":\"" + lfstop + "\",\"psf_deconvolve\":" + (psf_en ? "true" : "false") +
                    "},\"look\":" + build_look_json(look_id) + "}";
        }
        const uint32_t cur_fps = std::max(1U, mon.target_fps.load());
        gpr_capture_config cap_cfg{};
        cap_cfg.video.width = raw_width;
        cap_cfg.video.height = raw_height;
        cap_cfg.video.fps_num = cur_fps;
        cap_cfg.video.fps_den = 1;
        cap_cfg.video.quality = quality;
        cap_cfg.video.sample_bits = output_sample_bits;
        std::memcpy(cap_cfg.video.cfa, mapped.cfa, 4);
        cap_cfg.stride_bytes = (mapped.packed_csi2p || shift_16_to_12) ? (raw_width * 2U) : raw_stride;
        cap_cfg.max_inflight = queue_depth;
        cap_cfg.workspace_bytes = 256ULL * 1024 * 1024;
        cap_cfg.metadata = cmeta.data();
        cap_cfg.metadata_size = cmeta.size();

        sink = new_sink;
        gpr_capture_callbacks cb{};
        cb.user = &sink;
        cb.write = FileSink::write_cb;
        if (gpr_capture_create_with_codec(&cap_cfg, codec4, &cb, &cap) != GPR_CAPTURE_OK || !cap) {
            ::close(sink.fd);
            sink.fd = -1;
            cap = nullptr;
            return false;
        }
        uint32_t active_caq = mon.caq_mode.load();
        if (active_caq != GPR_AN03_CAQ_OFF)
            gpr_capture_set_an03_caq(cap, active_caq);
        std::memcpy(active_codec, codec4, 4);
        active_clip_path = path;
        take_accepted = 0;
        take_overruns = 0;
        take_first_ts_ns = 0;
        if (audio_device && audio_device[0]) audio_rec.start(path, audio_device);
        mon.is_recording.store(true);
        return true;
    };

    auto close_take = [&]() {
        if (!cap) return;
        mon.is_recording.store(false);
        last_finish_rc = gpr_capture_finish(cap);
        gpr_capture_get_stats(cap, &last_stats);
        gpr_capture_destroy(cap);
        cap = nullptr;
        if (sink.fd >= 0) {
            ::fsync(sink.fd);
            ::close(sink.fd);
            sink.fd = -1;
        }
        audio_rec.stop(take_first_ts_ns, last_stats.written);
    };

    std::atomic<bool> redis_sync_rec_desired{false};
    std::atomic<bool> redis_sync_rec_pending{false};

    auto start_live_take = [&]() -> bool {
        if (!live_daemon || mon.is_recording.load()) return false;
        std::string cstr;
        uint32_t tidx = 0;
        {
            std::lock_guard<std::mutex> lk(mon.ctrl_mu);
            cstr = mon.codec_str;
            tidx = ++mon.take_index;
        }
        char c4[4]{};
        parse_codec(cstr, c4);
        char fname[256];
        std::string low = cstr;
        for (char &ch : low) ch = (char)std::tolower((unsigned char)ch);
        const uint32_t live_fps = std::max(1U, mon.target_fps.load());
        std::snprintf(fname, sizeof(fname), "take_%03u_%ux%u_%ufps_%s.gvid",
                      tidx, raw_width, raw_height, live_fps, low.c_str());
        std::string full = std::string(output_dir) + "/" + fname;
        std::lock_guard<std::mutex> tlk(take_mu);
        if (open_take(full, c4)) {
            std::lock_guard<std::mutex> clk(mon.ctrl_mu);
            mon.current_clip_name = fname;
            mon.want_record.store(true);
            redis_sync_rec_desired.store(true);
            redis_sync_rec_pending.store(true);
            return true;
        }
        return false;
    };

    auto stop_live_take = [&]() {
        if (!live_daemon || !mon.is_recording.load()) return;
        mon.want_record.store(false);
        std::lock_guard<std::mutex> tlk(take_mu);
        close_take();
        redis_sync_rec_desired.store(false);
        redis_sync_rec_pending.store(true);
    };

    if (!live_daemon) {
        std::lock_guard<std::mutex> lk(take_mu);
        if (!open_take(output_path, initial_codec)) {
            requests.clear();
            allocator.reset();
            config.reset();
            camera->release();
            camera.reset();
            cm->stop();
            return 1;
        }
        mon.want_record.store(true);
        mon.current_clip_name = output_path;
    }

    std::mutex done_mu;
    std::condition_variable done_cv;
    std::atomic<uint32_t> seen_frames{0};
    std::atomic<bool> stopping{false};
    std::atomic<int64_t> atomic_exposure_us{0};
    std::atomic<int32_t> atomic_colour_temp_k{5000};
    std::atomic<float> atomic_gain{1.0f};
    std::atomic<float> atomic_cg_r{2.0f};
    std::atomic<float> atomic_cg_b{1.8f};
    gpr_anscombe_params last_anscombe{};

    std::vector<uint16_t> unpack_buf;
    if (mapped.packed_csi2p || shift_16_to_12) {
        unpack_buf.resize((size_t)raw_width * raw_height);
    }

    /* Optional HTTP viewfinder server + JPEG worker threads. */
    std::thread vf_worker;
    std::thread http_server;
    int listen_fd = -1;
    if (http_port > 0) {
        listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd >= 0) {
            int opt = 1;
            ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = INADDR_ANY;
            addr.sin_port = htons(http_port);
            if (::bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 16) == 0) {
                std::fprintf(stderr, "gpr_libcamera_app: live cinema monitor listening on http://0.0.0.0:%u/\n",
                             (unsigned)http_port);
                vf_worker = std::thread(encode_viewfinder_worker, &mon);
                http_server = std::thread([&]() {
                    while (!mon.quit.load()) {
                        int cfd = ::accept(listen_fd, nullptr, nullptr);
                        if (cfd < 0) {
                            if (mon.quit.load()) break;
                            continue;
                        }
                        std::thread([&, cfd]() {
                            char req_buf[2048]{};
                            ssize_t nr = ::recv(cfd, req_buf, sizeof(req_buf) - 1, 0);
                            if (nr <= 0) { ::close(cfd); return; }
                            std::string req_str(req_buf, (size_t)nr);
                            auto sp1 = req_str.find(' ');
                            auto sp2 = (sp1 == std::string::npos) ? std::string::npos : req_str.find(' ', sp1 + 1);
                            std::string uri = (sp1 != std::string::npos && sp2 != std::string::npos)
                                              ? req_str.substr(sp1 + 1, sp2 - sp1 - 1) : "/";

                            if (uri == "/" || uri.rfind("/index.html", 0) == 0) {
                                char hdr[256];
                                size_t blen = sizeof(kMonitorHtml) - 1;
                                int hlen = std::snprintf(hdr, sizeof(hdr),
                                    "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                                    "Cache-Control: no-store\r\nContent-Length: %zu\r\n\r\n", blen);
                                send_all(cfd, hdr, (size_t)hlen);
                                send_all(cfd, kMonitorHtml, blen);
                            } else if (uri.rfind("/manifest.json", 0) == 0) {
                                const char *mf =
                                    "{\"name\":\"GPR Cinema Monitor\",\"short_name\":\"GPR Cinema\","
                                    "\"display\":\"standalone\",\"orientation\":\"landscape\","
                                    "\"background_color\":\"#0b0c0e\",\"theme_color\":\"#0b0c0e\",\"start_url\":\"/\"}";
                                char hdr[256];
                                size_t blen = std::strlen(mf);
                                int hlen = std::snprintf(hdr, sizeof(hdr),
                                    "HTTP/1.1 200 OK\r\nContent-Type: application/manifest+json\r\n"
                                    "Cache-Control: no-store\r\nContent-Length: %zu\r\n\r\n", blen);
                                send_all(cfd, hdr, (size_t)hlen);
                                send_all(cfd, mf, blen);
                            } else if (uri.rfind("/frame.jpg", 0) == 0) {
                                std::vector<uint8_t> jpg;
                                {
                                    std::lock_guard<std::mutex> lk(mon.jpeg_mu);
                                    jpg = mon.latest_jpeg;
                                }
                                char hdr[256];
                                int hlen = std::snprintf(hdr, sizeof(hdr),
                                    "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\n"
                                    "Cache-Control: no-store\r\nContent-Length: %zu\r\n\r\n", jpg.size());
                                send_all(cfd, hdr, (size_t)hlen);
                                if (!jpg.empty()) send_all(cfd, jpg.data(), jpg.size());
                            } else if (uri.rfind("/stream.mjpg", 0) == 0) {
                                const char *mhdr =
                                    "HTTP/1.1 200 OK\r\n"
                                    "Cache-Control: no-store, no-cache, must-revalidate\r\n"
                                    "Pragma: no-cache\r\nConnection: close\r\n"
                                    "Content-Type: multipart/x-mixed-replace; boundary=gprframe\r\n\r\n";
                                if (send_all(cfd, mhdr, std::strlen(mhdr))) {
                                    uint64_t sent_seq = 0;
                                    while (!mon.quit.load()) {
                                        std::vector<uint8_t> jpg;
                                        {
                                            std::unique_lock<std::mutex> lk(mon.jpeg_mu);
                                            mon.jpeg_cv.wait_for(lk, std::chrono::milliseconds(250),
                                                [&] { return mon.quit.load() || mon.jpeg_seq > sent_seq; });
                                            if (mon.quit.load()) break;
                                            if (mon.jpeg_seq == sent_seq || mon.latest_jpeg.empty()) continue;
                                            sent_seq = mon.jpeg_seq;
                                            jpg = mon.latest_jpeg;
                                        }
                                        char phdr[160];
                                        int plen = std::snprintf(phdr, sizeof(phdr),
                                            "--gprframe\r\nContent-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n",
                                            jpg.size());
                                        if (!send_all(cfd, phdr, (size_t)plen) ||
                                            !send_all(cfd, jpg.data(), jpg.size()) ||
                                            !send_all(cfd, "\r\n", 2)) break;
                                    }
                                }
                            } else if (uri.rfind("/control", 0) == 0) {
                                std::string act = query_param(uri, "action");
                                std::string rc_p = query_param(uri, "rec");
                                std::string zm = query_param(uri, "zoom");
                                std::string pk = query_param(uri, "peaking");
                                std::string fc = query_param(uri, "false_color");
                                std::string vm = query_param(uri, "view");
                                std::string lk_p = query_param(uri, "look");
                                std::string fps_p = query_param(uri, "fps");
                                std::string res_p = query_param(uri, "res");
                                std::string wbk_p = query_param(uri, "wb_k");
                                std::string lens_p = query_param(uri, "lens");
                                std::string fst_p = query_param(uri, "fstop");
                                std::string psf_p = query_param(uri, "psf");
                                std::string zb = query_param(uri, "zebras");
                                std::string aw = query_param(uri, "awb_lock");
                                std::string et = query_param(uri, "ettr");
                                std::string sh = query_param(uri, "shutter_us");
                                std::string gn = query_param(uri, "gain");
                                std::string cd = query_param(uri, "codec");
                                std::string cq = query_param(uri, "caq");
                                std::string qt = query_param(uri, "quit");

                                if (act.empty() && !rc_p.empty()) act = (rc_p == "1" || rc_p == "true") ? "start" : "stop";
                                if (!zm.empty()) mon.focus_zoom.store(zm != "0");
                                if (!pk.empty()) mon.peaking.store(pk != "0");
                                if (!fc.empty()) mon.false_color.store(fc != "0");
                                if (vm == "filmic" || vm == "0") mon.view_mode.store(0);
                                else if (vm == "logc" || vm == "1") mon.view_mode.store(1);
                                else if (vm == "rec709" || vm == "2") mon.view_mode.store(2);
                                if (!lk_p.empty()) {
                                    std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                                    mon.active_look_id = lk_p;
                                }
                                if (!lens_p.empty()) {
                                    std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                                    mon.lens_name = lens_p;
                                }
                                if (!fst_p.empty()) {
                                    std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                                    mon.lens_fstop = fst_p;
                                }
                                if (!psf_p.empty()) mon.psf_intent.store(psf_p != "0" && psf_p != "off");
                                if (!wbk_p.empty()) {
                                    long wk = std::strtol(wbk_p.c_str(), nullptr, 10);
                                    if (wk == 0) {
                                        mon.manual_wb_k.store(0);
                                        mon.awb_locked.store(false);
                                    } else if (wk >= 2400 && wk <= 9000) {
                                        mon.manual_wb_k.store((int32_t)wk);
                                        mon.awb_locked.store(true);
                                    }
                                    mon.controls_dirty.store(true);
                                }
                                if (!fps_p.empty() && !mon.is_recording.load()) {
                                    unsigned long nf = std::strtoul(fps_p.c_str(), nullptr, 10);
                                    if (nf >= 1 && nf <= 60) {
                                        mon.target_fps.store((uint32_t)nf);
                                        mon.controls_dirty.store(true);
                                    }
                                }
                                if (!res_p.empty() && live_daemon && !mon.is_recording.load()) {
                                    auto xp = res_p.find('x');
                                    if (xp != std::string::npos) {
                                        unsigned long nw = std::strtoul(res_p.substr(0, xp).c_str(), nullptr, 10);
                                        unsigned long nh = std::strtoul(res_p.substr(xp + 1).c_str(), nullptr, 10);
                                        if (nw >= 640 && nw <= 4056 && nh >= 480 && nh <= 3040 &&
                                            (nw != raw_width || nh != raw_height)) {
                                            mon.reconfig_width.store((uint32_t)nw);
                                            mon.reconfig_height.store((uint32_t)nh);
                                            stopping.store(true);
                                            done_cv.notify_all();
                                        }
                                    }
                                }
                                if (!zb.empty()) mon.zebras.store(zb != "0");
                                if (!aw.empty()) { mon.awb_locked.store(aw != "0"); mon.controls_dirty.store(true); }
                                if (!et.empty()) {
                                    if (et == "lock") {
                                        mon.ettr_highlight_safe.store(true);
                                        mon.ettr_request_lock.store(true);
                                    } else {
                                        mon.ettr_highlight_safe.store(et != "0");
                                        if (et == "0") {
                                            std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                                            mon.ettr_hint.clear();
                                        }
                                        mon.controls_dirty.store(true);
                                    }
                                }
                                if (!sh.empty()) { mon.manual_shutter_us.store((uint32_t)std::strtoul(sh.c_str(), nullptr, 10)); mon.controls_dirty.store(true); }
                                if (!gn.empty()) { mon.manual_gain_x100.store((int32_t)std::lround(std::strtof(gn.c_str(), nullptr) * 100.0f)); mon.controls_dirty.store(true); }
                                if (!cd.empty() && !mon.is_recording.load()) {
                                    char tmp4[4]{};
                                    if (parse_codec(cd, tmp4)) {
                                        std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                                        mon.codec_str = (tmp4[0] == 'V') ? "VC5" : std::string(tmp4, 4);
                                    }
                                }
                                if (!cq.empty() && !mon.is_recording.load()) {
                                    if (cq == "off" || cq == "0") mon.caq_mode.store(GPR_AN03_CAQ_OFF);
                                    else if (cq == "medium" || cq == "med" || cq == "1") mon.caq_mode.store(GPR_AN03_CAQ_MEDIUM);
                                    else if (cq == "high" || cq == "420" || cq == "2") mon.caq_mode.store(GPR_AN03_CAQ_HIGH);
                                }
                                if (live_daemon && act == "start" && !mon.is_recording.load()) {
                                    start_live_take();
                                } else if (live_daemon && act == "stop" && mon.is_recording.load()) {
                                    stop_live_take();
                                }
                                if (qt == "1") {
                                    g_sigint.store(true);
                                    stopping.store(true);
                                    done_cv.notify_all();
                                }
                                const char *ok = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 11\r\n\r\n{\"ok\":true}";
                                send_all(cfd, ok, std::strlen(ok));
                            } else if (uri.rfind("/status", 0) == 0) {
                                std::string cstr, cname, lkstr, lname, lfstop, ehint;
                                {
                                    std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                                    cstr = mon.codec_str;
                                    cname = mon.current_clip_name;
                                    lkstr = mon.active_look_id;
                                    lname = mon.lens_name;
                                    lfstop = mon.lens_fstop;
                                    ehint = mon.ettr_hint;
                                }
                                const char *sensor_label = (camera_id_str.find("imx477") != std::string::npos) ? "Sony IMX477 (12.3MP)"
                                    : ((camera_id_str.find("imx585") != std::string::npos) ? "Sony IMX585 (STARVIS 2)"
                                    : ((camera_id_str.find("imx708") != std::string::npos) ? "Sony IMX708" : "libcamera RAW"));
                                const uint32_t live_fps = std::max(1U, mon.target_fps.load());
                                uint64_t rec_f = 0, ovr_f = 0;
                                {
                                    std::lock_guard<std::mutex> tlk(take_mu);
                                    rec_f = take_accepted;
                                    ovr_f = take_overruns;
                                }
                                float focus_val = 0.0f, fbal = 0.0f;
                                float fzones[5]{};
                                uint32_t hr[32]{}, hg[32]{}, hb[32]{};
                                uint8_t wlo[32]{}, wavg[32]{}, whi[32]{};
                                {
                                    std::lock_guard<std::mutex> jlk(mon.jpeg_mu);
                                    focus_val = mon.focus_score;
                                    fbal = mon.focus_balance;
                                    std::memcpy(fzones, mon.focus_zones, sizeof(fzones));
                                    std::memcpy(hr, mon.hist_r, sizeof(hr));
                                    std::memcpy(hg, mon.hist_g, sizeof(hg));
                                    std::memcpy(hb, mon.hist_b, sizeof(hb));
                                    std::memcpy(wlo, mon.wf_min, sizeof(wlo));
                                    std::memcpy(wavg, mon.wf_avg, sizeof(wavg));
                                    std::memcpy(whi, mon.wf_max, sizeof(whi));
                                }
                                std::string probe_dir = live_daemon ? std::string(output_dir) : std::string(output_path);
                                uint64_t free_b = query_disk_free_bytes(probe_dir);
                                uint32_t cur_caq = mon.caq_mode.load();
                                const char *caq_str = (cur_caq == GPR_AN03_CAQ_HIGH) ? "high"
                                    : ((cur_caq == GPR_AN03_CAQ_MEDIUM) ? "medium" : "off");
                                double an03_bps = (cur_caq == GPR_AN03_CAQ_HIGH) ? 0.98
                                    : ((cur_caq == GPR_AN03_CAQ_MEDIUM) ? 1.15 : 1.35);
                                double bps_est = (cstr == "AN03") ? an03_bps : ((cstr == "VC5" || cstr == "AN02") ? 1.65 : ((cstr == "AN01") ? 3.10 : 6.50));
                                double bytes_per_sec = ((double)raw_width * raw_height * bps_est / 8.0) * live_fps;
                                double est_min = (bytes_per_sec > 1.0) ? ((double)free_b / bytes_per_sec / 60.0) : 0.0;

                                auto arr32 = [](const uint32_t a[32]) {
                                    std::string s = "[";
                                    for (int i = 0; i < 32; ++i) {
                                        if (i) s += ",";
                                        s += std::to_string(a[i]);
                                    }
                                    s += "]";
                                    return s;
                                };
                                auto arr32u8 = [](const uint8_t a[32]) {
                                    std::string s = "[";
                                    for (int i = 0; i < 32; ++i) {
                                        if (i) s += ",";
                                        s += std::to_string((unsigned)a[i]);
                                    }
                                    s += "]";
                                    return s;
                                };
                                char body[2304];
                                int blen = std::snprintf(body, sizeof(body),
                                    "{\"recording\":%s,\"codec\":\"%s\",\"caq\":\"%s\",\"current_clip\":\"%s\","
                                    "\"width\":%u,\"height\":%u,\"sample_bits\":%u,\"fps\":%u,"
                                    "\"recorded_frames\":%llu,\"overruns\":%llu,"
                                    "\"exposure_us\":%lld,\"analogue_gain\":%.3f,\"colour_temperature_k\":%d,"
                                    "\"focus_score\":%.2f,\"focus_zones\":[%.2f,%.2f,%.2f,%.2f,%.2f],\"focus_balance\":%.3f,"
                                    "\"focus_zoom\":%s,\"peaking\":%s,\"false_color\":%s,\"view_mode\":\"%s\",\"look\":\"%s\",\"lens\":\"%s\",\"fstop\":\"%s\",\"psf_intent\":%s,\"sensor_model\":\"%s\",\"zebras\":%s,\"awb_locked\":%s,\"ettr\":%s,\"raw_highlight_pct\":%.1f,\"ettr_hint\":\"%s\","
                                    "\"cinepi_redis\":%s,\"calibrated_profile\":\"%s\","
                                    "\"disk_free_bytes\":%llu,\"est_minutes_remaining\":%.2f,",
                                    mon.is_recording.load() ? "true" : "false",
                                    cstr.c_str(), caq_str, cname.c_str(),
                                    raw_width, raw_height, output_sample_bits, live_fps,
                                    (unsigned long long)rec_f, (unsigned long long)ovr_f,
                                    (long long)atomic_exposure_us.load(), (double)atomic_gain.load(),
                                    (int)atomic_colour_temp_k.load(), (double)focus_val,
                                    (double)fzones[0], (double)fzones[1], (double)fzones[2], (double)fzones[3], (double)fzones[4],
                                    (double)fbal,
                                    mon.focus_zoom.load() ? "true" : "false",
                                    mon.peaking.load() ? "true" : "false",
                                    mon.false_color.load() ? "true" : "false",
                                    (mon.view_mode.load() == 0 ? "filmic" : (mon.view_mode.load() == 1 ? "logc" : "rec709")),
                                    lkstr.c_str(), lname.c_str(), lfstop.c_str(),
                                    mon.psf_intent.load() ? "true" : "false",
                                    sensor_label,
                                    mon.zebras.load() ? "true" : "false",
                                    mon.awb_locked.load() ? "true" : "false",
                                    mon.ettr_highlight_safe.load() ? "true" : "false",
                                    (double)mon.raw_highlight_pct.load(),
                                    ehint.c_str(),
                                    mon.cinepi_redis_connected.load() ? "true" : "false",
                                    cam_prof.active ? cam_prof.name.c_str() : "",
                                    (unsigned long long)free_b, est_min);
                                std::string full_json = std::string(body, (size_t)blen) +
                                    "\"hist_r\":" + arr32(hr) + ",\"hist_g\":" + arr32(hg) +
                                    ",\"hist_b\":" + arr32(hb) +
                                    ",\"wf_min\":" + arr32u8(wlo) + ",\"wf_avg\":" + arr32u8(wavg) +
                                    ",\"wf_max\":" + arr32u8(whi) + "}";
                                char hdr[256];
                                int hlen = std::snprintf(hdr, sizeof(hdr),
                                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                    "Cache-Control: no-store\r\nContent-Length: %zu\r\n\r\n", full_json.size());
                                send_all(cfd, hdr, (size_t)hlen);
                                send_all(cfd, full_json.data(), full_json.size());
                            } else if (live_daemon && uri.rfind("/takes", 0) == 0) {
                                std::vector<std::pair<std::string, uint64_t>> list;
                                if (DIR *d = ::opendir(output_dir)) {
                                    while (struct dirent *ent = ::readdir(d)) {
                                        std::string nm = ent->d_name;
                                        if (nm.size() > 5 && nm.substr(nm.size() - 5) == ".gvid") {
                                            struct stat st{};
                                            std::string fp = std::string(output_dir) + "/" + nm;
                                            if (::stat(fp.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                                                list.emplace_back(nm, (uint64_t)st.st_size);
                                            }
                                        }
                                    }
                                    ::closedir(d);
                                }
                                std::sort(list.begin(), list.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
                                std::string js = "[";
                                for (size_t i = 0; i < list.size(); ++i) {
                                    if (i) js += ",";
                                    js += "{\"name\":\"" + list[i].first + "\",\"bytes\":" + std::to_string(list[i].second) + "}";
                                }
                                js += "]";
                                char hdr[256];
                                int hlen = std::snprintf(hdr, sizeof(hdr),
                                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                                    "Cache-Control: no-store\r\nContent-Length: %zu\r\n\r\n", js.size());
                                send_all(cfd, hdr, (size_t)hlen);
                                send_all(cfd, js.data(), js.size());
                            } else if (live_daemon && uri.rfind("/download/", 0) == 0) {
                                std::string fn = uri.substr(10);
                                auto qpos = fn.find('?');
                                if (qpos != std::string::npos) fn.resize(qpos);
                                struct stat st{};
                                std::string fp = std::string(output_dir) + "/" + fn;
                                if (fn.empty() || fn.find('/') != std::string::npos || fn.find("..") != std::string::npos ||
                                    ::stat(fp.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                                    const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
                                    send_all(cfd, nf, std::strlen(nf));
                                } else {
                                    int dfd = ::open(fp.c_str(), O_RDONLY);
                                    if (dfd >= 0) {
                                        char hdr[512];
                                        int hlen = std::snprintf(hdr, sizeof(hdr),
                                            "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                                            "Content-Disposition: attachment; filename=\"%s\"\r\n"
                                            "Content-Length: %llu\r\n\r\n",
                                            fn.c_str(), (unsigned long long)st.st_size);
                                        if (send_all(cfd, hdr, (size_t)hlen)) {
                                            std::vector<uint8_t> chunk(262144);
                                            while (ssize_t nr_d = ::read(dfd, chunk.data(), chunk.size())) {
                                                if (nr_d <= 0 || !send_all(cfd, chunk.data(), (size_t)nr_d)) break;
                                            }
                                        }
                                        ::close(dfd);
                                    }
                                }
                            } else {
                                const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n";
                                send_all(cfd, nf, std::strlen(nf));
                            }
                            ::close(cfd);
                        }).detach();
                    }
                });
            } else {
                std::fprintf(stderr, "gpr_libcamera_app: warning: could not bind HTTP port %u\n", (unsigned)http_port);
                ::close(listen_fd);
                listen_fd = -1;
            }
        }
    }

    /* Optional CinePi Redis GPIO / Rotary-Encoder / I2C-OLED hardware bridge thread (--cinepi-redis). */
    std::thread cinepi_worker;
    if (cinepi_redis_ep && cinepi_redis_ep[0]) {
        std::string ep_str(cinepi_redis_ep);
        cinepi_worker = std::thread([&, ep_str]() {
            CinePiRedisClient rc;
            std::string last_rec, last_iso, last_shut_a, last_codec;
            while (!mon.quit.load()) {
                if (rc.fd < 0) {
                    if (!rc.connect_endpoint(ep_str)) {
                        mon.cinepi_redis_connected.store(false);
                        std::this_thread::sleep_for(std::chrono::milliseconds(500));
                        continue;
                    }
                    mon.cinepi_redis_connected.store(true);
                    rc.set("is_mounted", "1");
                    rc.set("width", std::to_string(raw_width));
                    rc.set("height", std::to_string(raw_height));
                    rc.set("fps", std::to_string(fps));
                }

                if (redis_sync_rec_pending.exchange(false)) {
                    std::string v = redis_sync_rec_desired.load() ? "1" : "0";
                    rc.set("rec", v);
                    last_rec = v;
                }

                std::string val;
                bool ex = false;
                if (live_daemon && rc.get("rec", &val, &ex) && ex && val != last_rec) {
                    last_rec = val;
                    if (val == "1" && !mon.is_recording.load()) start_live_take();
                    else if (val == "0" && mon.is_recording.load()) stop_live_take();
                }
                if (rc.fd >= 0 && rc.get("iso", &val, &ex) && ex && val != last_iso) {
                    last_iso = val;
                    long iso_v = std::strtol(val.c_str(), nullptr, 10);
                    if (iso_v >= 0 && iso_v <= 6400) {
                        mon.manual_gain_x100.store((int32_t)iso_v);
                        mon.controls_dirty.store(true);
                    }
                }
                if (rc.fd >= 0 && rc.get("shutter_a", &val, &ex) && ex && val != last_shut_a) {
                    last_shut_a = val;
                    double deg = std::strtod(val.c_str(), nullptr);
                    if (deg <= 0.0) {
                        mon.manual_shutter_us.store(0U);
                        mon.controls_dirty.store(true);
                    } else if (deg >= 1.0 && deg <= 360.0) {
                        uint32_t us = (uint32_t)std::lround((deg / 360.0) * (1000000.0 / (double)fps));
                        mon.manual_shutter_us.store(us);
                        mon.controls_dirty.store(true);
                    }
                }
                if (rc.fd >= 0 && !mon.is_recording.load() && rc.get("gvid_codec", &val, &ex) && ex && val != last_codec) {
                    last_codec = val;
                    char tmp4[4]{};
                    if (parse_codec(val, tmp4)) {
                        std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                        mon.codec_str = (tmp4[0] == 'V') ? "VC5" : std::string(tmp4, 4);
                    }
                }

                if (rc.fd >= 0) {
                    uint64_t rec_f = 0, ovr_f = 0;
                    {
                        std::lock_guard<std::mutex> tlk(take_mu);
                        rec_f = take_accepted;
                        ovr_f = take_overruns;
                    }
                    std::string cstr;
                    {
                        std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                        cstr = mon.codec_str;
                    }
                    float fscore = 0.0f, fbal = 0.0f;
                    {
                        std::lock_guard<std::mutex> jlk(mon.jpeg_mu);
                        fscore = mon.focus_score;
                        fbal = mon.focus_balance;
                    }
                    std::string pdir = live_daemon ? std::string(output_dir) : std::string(output_path);
                    uint64_t free_b = query_disk_free_bytes(pdir);
                    char num_buf[64];
                    rc.set("is_recording", mon.is_recording.load() ? "1" : "0");
                    rc.set("is_writing_buf", mon.is_recording.load() ? "1" : "0");
                    rc.set("frames", std::to_string(rec_f));
                    rc.set("overruns", std::to_string(ovr_f));
                    rc.set("color_temp", std::to_string((int)atomic_colour_temp_k.load()));
                    rc.set("gvid_codec", cstr);
                    std::snprintf(num_buf, sizeof(num_buf), "%.1f", (double)free_b / 1073741824.0);
                    rc.set("space_left", num_buf);
                    std::snprintf(num_buf, sizeof(num_buf), "%.2f", (double)fscore);
                    rc.set("focus_score", num_buf);
                    std::snprintf(num_buf, sizeof(num_buf), "%.3f", (double)fbal);
                    rc.set("focus_balance", num_buf);
                } else {
                    mon.cinepi_redis_connected.store(false);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(120));
            }
        });
    }

    camera->requestCompleted.connect(camera.get(), [&](libcamera::Request *request) {
        if (request->status() == libcamera::Request::RequestCancelled || stopping.load()) return;
        if (g_sigint.load()) {
            stopping.store(true);
            std::lock_guard<std::mutex> lk(done_mu);
            done_cv.notify_all();
            return;
        }

        uint32_t seq_idx = seen_frames.fetch_add(1);
        int64_t exp_us = atomic_exposure_us.load();
        float ag_val = atomic_gain.load();
        int32_t ct_k = atomic_colour_temp_k.load();
        float cgr = atomic_cg_r.load(), cgb = atomic_cg_b.load();

        if (auto exp = request->metadata().get(libcamera::controls::ExposureTime)) { exp_us = *exp; atomic_exposure_us.store(exp_us); }
        if (auto ag = request->metadata().get(libcamera::controls::AnalogueGain)) { ag_val = *ag; atomic_gain.store(ag_val); }
        if (auto ct = request->metadata().get(libcamera::controls::ColourTemperature)) { ct_k = (int32_t)*ct; atomic_colour_temp_k.store(ct_k); }
        if (auto cg = request->metadata().get(libcamera::controls::ColourGains)) {
            if (cg->size() >= 2) { cgr = (*cg)[0]; cgb = (*cg)[1]; atomic_cg_r.store(cgr); atomic_cg_b.store(cgb); }
        }
        uint32_t black_16 = 4096U;
        if (auto sbl = request->metadata().get(libcamera::controls::SensorBlackLevels)) {
            if (!sbl->empty() && (*sbl)[0] > 0) black_16 = (uint32_t)(*sbl)[0];
        }
        uint32_t black_adu = (output_sample_bits == 16) ? black_16 : (black_16 >> (16 - output_sample_bits));

        /* Push viewfinder frames to the non-blocking JPEG monitor worker (full 24fps with libjpeg-turbo, ~8fps fallback). */
#ifdef GPR_HAVE_TURBOJPEG
        constexpr uint32_t kVfStride = 1U;
#else
        constexpr uint32_t kVfStride = 3U;
#endif
        if (listen_fd >= 0 && (seq_idx % kVfStride == 0U)) {
            if (mon.focus_zoom.load()) {
                auto rit = request->buffers().find(raw_stream);
                if (rit != request->buffers().end()) {
                    const auto &rp = rit->second->planes()[0];
                    size_t rlen = rp.offset + rp.length;
                    void *raddr = ::mmap(nullptr, rlen, PROT_READ, MAP_SHARED, rp.fd.get(), 0);
                    if (raddr != MAP_FAILED) {
                        std::unique_lock<std::mutex> vlk(mon.vf_mu, std::try_to_lock);
                        if (vlk.owns_lock()) {
                            uint32_t zw = 0, zh = 0;
                            crop_raw_center_1to1_rgb888(
                                static_cast<const uint8_t *>(raddr) + rp.offset,
                                raw_stride, raw_width, raw_height,
                                mapped.packed_csi2p, shift_16_to_12,
                                output_sample_bits, mapped.cfa,
                                black_adu, cgr, cgb, &zw, &zh, &mon.raw_vf);
                            mon.vf_width = zw;
                            mon.vf_height = zh;
                            mon.vf_stride = zw * 3U;
                            mon.vf_format = "RGB888";
                            mon.vf_seq++;
                            mon.vf_cv.notify_one();
                        }
                        ::munmap(raddr, rlen);
                    }
                }
            } else if (vf_stream) {
                auto vit = request->buffers().find(vf_stream);
                if (vit != request->buffers().end()) {
                    const auto &vp = vit->second->planes()[0];
                    size_t vlen = vp.offset + vp.length;
                    void *vaddr = ::mmap(nullptr, vlen, PROT_READ, MAP_SHARED, vp.fd.get(), 0);
                    if (vaddr != MAP_FAILED) {
                        const uint8_t *vbase = static_cast<const uint8_t *>(vaddr) + vp.offset;
                        size_t copy_bytes = std::min((size_t)vp.length, (size_t)vf_stride * vf_height);
                        {
                            std::unique_lock<std::mutex> vlk(mon.vf_mu, std::try_to_lock);
                            if (vlk.owns_lock()) {
                                mon.vf_width = vf_width;
                                mon.vf_height = vf_height;
                                mon.vf_stride = vf_stride;
                                mon.vf_format = vf_pf_str;
                                mon.raw_vf.assign(vbase, vbase + copy_bytes);
                                mon.vf_seq++;
                                mon.vf_cv.notify_one();
                            }
                        }
                        ::munmap(vaddr, vlen);
                    }
                }
            }
        }

        /* Submit RAW frame if warmed up and recording is active. */
        if (seq_idx >= warmup_frames && mon.want_record.load()) {
            std::lock_guard<std::mutex> tlk(take_mu);
            if (cap && (live_daemon || take_accepted < target_frames)) {
                auto it = request->buffers().find(raw_stream);
                if (it != request->buffers().end()) {
                    const libcamera::FrameBuffer *fb = it->second;
                    const auto &plane = fb->planes()[0];
                    size_t map_len = plane.offset + plane.length;
                    void *addr = ::mmap(nullptr, map_len, PROT_READ, MAP_SHARED, plane.fd.get(), 0);
                    if (addr != MAP_FAILED) {
                        const uint8_t *base = static_cast<const uint8_t *>(addr) + plane.offset;
                        uint64_t ts_ns = fb->metadata().timestamp;
                        if (auto st = request->metadata().get(libcamera::controls::SensorTimestamp)) {
                            ts_ns = (uint64_t)*st;
                        }
                        gpr_anscombe_params ap = compute_sensor_anscombe(
                            camera_id_str, raw_width, output_sample_bits, black_adu, ag_val, noise_ov);
                        last_anscombe = ap;

                        std::string dng_meta = build_dng_raw_metadata(
                            raw_width, raw_height, output_sample_bits, mapped.cfa, ap, cgr, cgb, lens_shading_tag, cam_prof);
                        char hdr_json[440];
                        std::snprintf(hdr_json, sizeof(hdr_json),
                            "{\"sensor_sequence\":%u,\"sensor_timestamp_ns\":%llu,\"exposure_us\":%lld,"
                            "\"analogue_gain\":%.4f,\"colour_temperature_k\":%d,"
                            "\"noise_alpha_adu\":%.5f,\"noise_read_sigma_adu\":%.5f,\"raw_metadata\":",
                            fb->metadata().sequence, (unsigned long long)ts_ns,
                            (long long)exp_us, (double)ag_val, (int)ct_k,
                            (double)ap.gain_alpha, (double)ap.read_sigma);
                        std::string fmeta = std::string(hdr_json) + dng_meta + "}";

                        gpr_capture_frame frame{};
                        frame.index = take_accepted;
                        frame.timestamp_ns = ts_ns;
                        frame.metadata = fmeta.data();
                        frame.metadata_size = fmeta.size();
                        if (mapped.packed_csi2p) {
                            unpack_csi2p_12(base, raw_stride, unpack_buf.data(), raw_width, raw_height);
                            frame.data = unpack_buf.data();
                            frame.size_bytes = unpack_buf.size() * sizeof(uint16_t);
                        } else if (shift_16_to_12) {
                            downshift_16_to_12(base, raw_stride, unpack_buf.data(), raw_width, raw_height);
                            frame.data = unpack_buf.data();
                            frame.size_bytes = unpack_buf.size() * sizeof(uint16_t);
                        } else {
                            frame.data = base;
                            frame.size_bytes = plane.length;
                        }
                        int sub_rc = gpr_capture_submit_anscombe(cap, &frame, &ap, 0);
                        if (sub_rc == GPR_CAPTURE_OK) {
                            if (take_accepted == 0) take_first_ts_ns = ts_ns;
                            take_accepted++;
                        } else if (sub_rc == GPR_CAPTURE_BUSY) {
                            take_overruns++;
                        }
                        ::munmap(addr, map_len);
                    }
                }
            }
            if (!live_daemon && take_accepted >= target_frames) {
                stopping.store(true);
                std::lock_guard<std::mutex> dlk(done_mu);
                done_cv.notify_all();
                return;
            }
        }

        /* 1-Tap RAW 12-bit ETTR Lock: measure 99.8th-percentile highlight ceiling & lock manual exposure (180° priority) */
        if (mon.ettr_request_lock.exchange(false)) {
            auto rit = request->buffers().find(raw_stream);
            if (rit != request->buffers().end()) {
                const auto &rp = rit->second->planes()[0];
                size_t rlen = rp.offset + rp.length;
                void *raddr = ::mmap(nullptr, rlen, PROT_READ, MAP_SHARED, rp.fd.get(), 0);
                if (raddr != MAP_FAILED) {
                    const uint8_t *base = static_cast<const uint8_t *>(raddr) + rp.offset;
                    uint32_t hist256[256]{};
                    uint32_t total_s = 0;
                    const uint32_t white_val = (output_sample_bits == 16U) ? 65535U : ((1U << output_sample_bits) - 1U);
                    const uint32_t denom = (white_val > black_adu) ? (white_val - black_adu) : 1U;
                    for (uint32_t y = 0; y < raw_height; y += 8) {
                        const uint8_t *row = base + (size_t)y * raw_stride;
                        if (mapped.packed_csi2p) {
                            for (uint32_t x = 0; x + 1 < raw_width; x += 8) {
                                size_t bo = (size_t)(x / 2) * 3;
                                uint32_t p0 = ((uint32_t)row[bo] << 4) | (row[bo + 2] & 0x0FU);
                                uint32_t v = (p0 > black_adu) ? (p0 - black_adu) : 0U;
                                uint32_t b = std::min(255U, (v * 255U) / denom);
                                hist256[b]++;
                                total_s++;
                            }
                        } else {
                            const uint16_t *r16 = reinterpret_cast<const uint16_t *>(row);
                            for (uint32_t x = 0; x < raw_width; x += 8) {
                                uint32_t p0 = shift_16_to_12 ? ((uint32_t)r16[x] >> 4) : (uint32_t)r16[x];
                                uint32_t v = (p0 > black_adu) ? (p0 - black_adu) : 0U;
                                uint32_t b = std::min(255U, (v * 255U) / denom);
                                hist256[b]++;
                                total_s++;
                            }
                        }
                    }
                    ::munmap(raddr, rlen);

                    /* Find 99.8th percentile raw highlight level */
                    uint32_t target_cnt = (uint32_t)(total_s * 0.998);
                    uint32_t acc = 0, p998_bin = 255;
                    for (uint32_t i = 0; i < 256; ++i) {
                        acc += hist256[i];
                        if (acc >= target_cnt) { p998_bin = i; break; }
                    }
                    float p998 = std::max(0.015f, (float)p998_bin / 255.0f);
                    mon.raw_highlight_pct.store(p998 * 100.0f);

                    /* Solve for 94% raw highlight ceiling with 180° cinema shutter priority */
                    float ratio = std::min(8.0f, std::max(0.125f, 0.94f / p998));
                    uint32_t live_fps = std::max(1U, mon.target_fps.load());
                    double period_us = 1000000.0 / (double)live_fps;
                    double sh_180 = period_us * 0.5;
                    double cur_sh = (exp_us > 50) ? (double)exp_us : sh_180;
                    double cur_gn = (ag_val > 0.5f) ? (double)ag_val : 1.0;
                    double target_ev = cur_sh * cur_gn * (double)ratio;

                    double new_sh = sh_180;
                    double new_gn = target_ev / sh_180;
                    std::string hint;
                    if (new_gn < 1.0) {
                        new_gn = 1.0;
                        new_sh = std::max(100.0, std::min(sh_180, target_ev));
                        hint = "ETTR LOCKED · ADD ND / STOP DOWN";
                    } else if (new_gn > 8.0) {
                        new_gn = 8.0;
                        new_sh = std::max(sh_180, std::min(period_us - 500.0, target_ev / 8.0));
                        hint = "ETTR LOCKED · OPEN IRIS";
                    } else {
                        hint = "ETTR LOCKED (180°)";
                    }
                    mon.manual_shutter_us.store((uint32_t)std::lround(new_sh));
                    mon.manual_gain_x100.store((int32_t)std::lround(new_gn * 100.0));
                    mon.controls_dirty.store(true);
                    {
                        std::lock_guard<std::mutex> lk(mon.ctrl_mu);
                        mon.ettr_hint = hint;
                    }
                }
            }
        }

        request->reuse(libcamera::Request::ReuseBuffers);
        if (mon.controls_dirty.exchange(false)) {
            uint32_t live_fps = std::max(1U, mon.target_fps.load());
            int64_t f_us = (int64_t)(1000000ULL / live_fps);
            request->controls().set(libcamera::controls::FrameDurationLimits,
                                    libcamera::Span<const int64_t, 2>({ f_us, f_us }));
            uint32_t sh_u = mon.manual_shutter_us.load();
            int32_t gn_x100 = mon.manual_gain_x100.load();
            if (sh_u == 0 && gn_x100 == 0) {
                request->controls().set(libcamera::controls::AeEnable, true);
                request->controls().set(libcamera::controls::ExposureValue,
                                        mon.ettr_highlight_safe.load() ? -0.7f : 0.0f);
            } else {
                request->controls().set(libcamera::controls::AeEnable, false);
                if (sh_u > 0) request->controls().set(libcamera::controls::ExposureTime, (int32_t)sh_u);
                if (gn_x100 > 0) request->controls().set(libcamera::controls::AnalogueGain, (float)gn_x100 / 100.0f);
            }
            int32_t wk = mon.manual_wb_k.load();
            if (wk >= 2400 && wk <= 9000) {
                request->controls().set(libcamera::controls::AwbEnable, false);
                /* Calibrated IMX477 Kelvin -> (R_gain, B_gain) curve (2800K..7500K) */
                float t = std::min(1.0f, std::max(0.0f, ((float)wk - 2800.0f) / (7500.0f - 2800.0f)));
                float r_g = 1.95f + t * (3.65f - 1.95f);
                float b_g = 2.45f + t * (1.28f - 2.45f);
                request->controls().set(libcamera::controls::ColourGains,
                                        libcamera::Span<const float, 2>({ r_g, b_g }));
            } else {
                request->controls().set(libcamera::controls::AwbEnable, !mon.awb_locked.load());
            }
        }
        camera->queueRequest(request);
    });

    libcamera::ControlList start_controls(camera->controls());
    int64_t frame_us = (int64_t)(1000000ULL / fps);
    start_controls.set(libcamera::controls::FrameDurationLimits,
                       libcamera::Span<const int64_t, 2>({ frame_us, frame_us }));
    if (shutter_us > 0) {
        start_controls.set(libcamera::controls::AeEnable, false);
        start_controls.set(libcamera::controls::ExposureTime, (int32_t)shutter_us);
    }
    if (manual_gain > 0.0f) {
        start_controls.set(libcamera::controls::AeEnable, false);
        start_controls.set(libcamera::controls::AnalogueGain, manual_gain);
    }

    auto t0 = std::chrono::steady_clock::now();
    if (camera->start(&start_controls) != 0) {
        std::fprintf(stderr, "gpr_libcamera_app: camera->start() failed\n");
        camera->requestCompleted.disconnect(camera.get());
        {
            std::lock_guard<std::mutex> tlk(take_mu);
            close_take();
        }
        mon.quit.store(true);
        if (listen_fd >= 0) { ::shutdown(listen_fd, SHUT_RDWR); ::close(listen_fd); }
        mon.vf_cv.notify_all();
        mon.jpeg_cv.notify_all();
        if (vf_worker.joinable()) vf_worker.join();
        if (http_server.joinable()) http_server.join();
        if (cinepi_worker.joinable()) cinepi_worker.join();
        requests.clear();
        allocator.reset();
        config.reset();
        camera->release();
        camera.reset();
        cm->stop();
        return 1;
    }

    for (auto &req : requests) camera->queueRequest(req.get());
    {
        std::unique_lock<std::mutex> lk(done_mu);
        done_cv.wait(lk, [&] { return stopping.load() || g_sigint.load(); });
    }
    stopping.store(true);
    camera->stop();
    camera->requestCompleted.disconnect(camera.get());

    uint64_t final_overruns = 0;
    {
        std::lock_guard<std::mutex> tlk(take_mu);
        final_overruns = take_overruns;
        close_take();
    }
    auto t1 = std::chrono::steady_clock::now();
    double elapsed_s = std::chrono::duration<double>(t1 - t0).count();

    mon.quit.store(true);
    if (listen_fd >= 0) { ::shutdown(listen_fd, SHUT_RDWR); ::close(listen_fd); }
    mon.vf_cv.notify_all();
    mon.jpeg_cv.notify_all();
    if (vf_worker.joinable()) vf_worker.join();
    if (http_server.joinable()) http_server.join();
    if (cinepi_worker.joinable()) cinepi_worker.join();

    requests.clear();
    allocator.reset();
    config.reset();
    camera->release();
    camera.reset();
    cm->stop();

    /* Clean in-process resolution switch via execv() when requested via /control?res=WxH */
    const uint32_t rw = mon.reconfig_width.load();
    const uint32_t rh = mon.reconfig_height.load();
    if (live_daemon && rw >= 640 && rh >= 480) {
        std::vector<std::string> args_s;
        args_s.push_back(argv[0]);
        for (int i = 1; i < argc; ++i) {
            if ((!std::strcmp(argv[i], "--width") || !std::strcmp(argv[i], "--height") || !std::strcmp(argv[i], "--fps")) && i + 1 < argc) {
                ++i;
                continue;
            }
            args_s.push_back(argv[i]);
        }
        uint32_t new_fps = std::max(1U, mon.target_fps.load());
        if (rw > 2400U && new_fps > 10U) new_fps = 10U; /* IMX477 full 12.3MP caps at 10 fps */
        args_s.push_back("--width"); args_s.push_back(std::to_string(rw));
        args_s.push_back("--height"); args_s.push_back(std::to_string(rh));
        args_s.push_back("--fps"); args_s.push_back(std::to_string(new_fps));
        std::vector<char *> exec_argv;
        for (auto &s : args_s) exec_argv.push_back(&s[0]);
        exec_argv.push_back(nullptr);
        ::execv(argv[0], exec_argv.data());
    }

    std::printf("{\"schema\":\"gpr.libcamera_capture.v1\",\"camera_id\":\"%s\",\"pixel_format\":\"%s\","
                "\"width\":%u,\"height\":%u,\"sample_bits\":%u,\"cfa\":\"%s\",\"codec\":\"%.4s\","
                "\"written\":%llu,\"overruns\":%llu,\"warmup_frames\":%u,\"elapsed_s\":%.3f,"
                "\"exposure_us\":%lld,\"analogue_gain\":%.3f,\"colour_temperature_k\":%d,"
                "\"colour_gains\":[%.3f,%.3f],\"noise_alpha_adu\":%.4f,\"noise_read_sigma_adu\":%.4f,"
                "\"payload_bytes\":%llu,\"error\":%d}\n",
                camera_id_str.c_str(), negotiated_pf_str.c_str(),
                raw_width, raw_height, output_sample_bits, mapped.cfa, active_codec,
                (unsigned long long)last_stats.written, (unsigned long long)final_overruns,
                warmup_frames, elapsed_s,
                (long long)atomic_exposure_us.load(), (double)atomic_gain.load(),
                (int)atomic_colour_temp_k.load(),
                (double)atomic_cg_r.load(), (double)atomic_cg_b.load(),
                (double)last_anscombe.gain_alpha, (double)last_anscombe.read_sigma,
                (unsigned long long)last_stats.payload_bytes, last_finish_rc);
    return last_finish_rc == 0 ? 0 : 1;
}
