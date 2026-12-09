/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Production libcamera -> gpr_capture adapter for Linux / Raspberry Pi 5.
 *
 * Features:
 * - Negotiates uncompressed Bayer RAW (12-bit CSI-2 packed or 16-bit unpacked on Pi 5 RP1)
 * - Runs an auxiliary ISP Viewfinder stream so PiSP IPA executes real-time AE/AGC & AWB
 * - Locks frame rate via FrameDurationLimits (plus optional manual --shutter-us / --gain)
 * - Warms up AE/AWB before recording (--warmup-frames, default 15)
 * - Embeds self-contained gpr.raw_metadata.v1 DNG calibration (BlackLevel, WhiteLevel,
 *   IMX477 ColorMatrix1, live AsShotNeutral from AWB ColourGains, Make/Model) per frame
 *   so `gpr_cam.py export` and `gpr_cam.py render` work immediately without external sidecars.
 */
#include "gpr_capture.h"
#include "gpr_gvid.h"

#include <libcamera/libcamera.h>
#include <libcamera/control_ids.h>
#include <libcamera/formats.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace {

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
    char buf[512];
    std::snprintf(buf, sizeof(buf), "{\"code\":%u,\"type\":%u,\"count\":%u,\"data\":\"%s\"}",
                  code, type, count, b64.c_str());
    return std::string(buf);
}

static void put_u16_le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put_i32_le(uint8_t *p, int32_t v) { put_u32_le(p, (uint32_t)v); }

static std::string build_dng_raw_metadata(uint32_t width, uint32_t height, uint32_t sample_bits,
                                          const char *cfa, uint32_t black_adu,
                                          float gain_r, float gain_b) {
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

    uint8_t bl_dim[4]; put_u16_le(bl_dim, 1); put_u16_le(bl_dim + 2, 1);
    tags.push_back(pack_tiff_record(50713, 3, 2, bl_dim, 4));

    uint8_t bl_val[4]; put_u32_le(bl_val, black_adu);
    tags.push_back(pack_tiff_record(50714, 4, 1, bl_val, 4));

    uint32_t white_adu = (sample_bits == 16) ? 65535U : ((1U << sample_bits) - 1U);
    uint8_t wl_val[4]; put_u32_le(wl_val, white_adu);
    tags.push_back(pack_tiff_record(50717, 4, 1, wl_val, 4));

    /* Calibrated Sony IMX477 D65 ColorMatrix1 (XYZ -> CameraRGB, scaled x10000). */
    const int32_t cm1_num[9] = { 8545, -2891, -708, -3656, 11725, 2219, -592, 1732, 5412 };
    uint8_t cm1[72];
    for (int i = 0; i < 9; ++i) {
        put_i32_le(cm1 + i * 8, cm1_num[i]);
        put_i32_le(cm1 + i * 8 + 4, 10000);
    }
    tags.push_back(pack_tiff_record(50721, 10, 9, cm1, 72));
    uint8_t ill1[2]; put_u16_le(ill1, 21); /* D65 */
    tags.push_back(pack_tiff_record(50778, 3, 1, ill1, 2));

    /* AsShotNeutral = [1/gain_r, 1.0, 1/gain_b] as RATIONAL (type 5). */
    if (!(gain_r > 0.1f && gain_r < 16.0f)) gain_r = 2.0f;
    if (!(gain_b > 0.1f && gain_b < 16.0f)) gain_b = 1.8f;
    uint8_t asn[24];
    put_u32_le(asn + 0, 10000U); put_u32_le(asn + 4, (uint32_t)std::lround(gain_r * 10000.0f));
    put_u32_le(asn + 8, 10000U); put_u32_le(asn + 12, 10000U);
    put_u32_le(asn + 16, 10000U); put_u32_le(asn + 20, (uint32_t)std::lround(gain_b * 10000.0f));
    tags.push_back(pack_tiff_record(50728, 5, 3, asn, 24));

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

} // namespace

int main(int argc, char **argv) {
    const char *output_path = nullptr;
    const char *codec_arg = "an01";
    const char *clip_meta_path = nullptr;
    uint32_t target_frames = 120;
    uint32_t warmup_frames = 15;
    uint32_t fps = 24;
    uint32_t quality = 3;
    uint32_t queue_depth = 12;
    uint32_t req_width = 0, req_height = 0;
    uint32_t shutter_us = 0;
    float manual_gain = 0.0f;
    bool prefer_12bit = true;

    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--output") && i + 1 < argc) output_path = argv[++i];
        else if (!std::strcmp(argv[i], "--codec") && i + 1 < argc) codec_arg = argv[++i];
        else if (!std::strcmp(argv[i], "--clip-metadata") && i + 1 < argc) clip_meta_path = argv[++i];
        else if (!std::strcmp(argv[i], "--width") && i + 1 < argc) req_width = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--height") && i + 1 < argc) req_height = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) target_frames = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--warmup-frames") && i + 1 < argc) warmup_frames = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--fps") && i + 1 < argc) fps = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--quality") && i + 1 < argc) quality = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--queue") && i + 1 < argc) queue_depth = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--shutter-us") && i + 1 < argc) shutter_us = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--gain") && i + 1 < argc) manual_gain = std::strtof(argv[++i], nullptr);
        else if (!std::strcmp(argv[i], "--prefer-16bit")) prefer_12bit = false;
        else if (!std::strcmp(argv[i], "--help")) {
            std::printf("usage: gpr_libcamera_app --output clip.gvid [--codec an01|vc5|bl01] [--width W --height H]\n"
                        "  [--frames 120] [--warmup-frames 15] [--fps 24] [--quality 3] [--queue 12]\n"
                        "  [--shutter-us 0] [--gain 0.0] [--prefer-16bit] [--clip-metadata meta.json]\n");
            return 0;
        }
    }

    char codec_fourcc[4] = {'V', 'C', '5', '\0'};
    if (!std::strcmp(codec_arg, "bl01") || !std::strcmp(codec_arg, "BL01")) std::memcpy(codec_fourcc, "BL01", 4);
    else if (!std::strcmp(codec_arg, "an01") || !std::strcmp(codec_arg, "AN01")) std::memcpy(codec_fourcc, "AN01", 4);
    else if (std::strcmp(codec_arg, "vc5") && std::strcmp(codec_arg, "VC5")) {
        std::fprintf(stderr, "gpr_libcamera_app: unsupported --codec %s (use vc5, an01, or bl01)\n", codec_arg);
        return 1;
    }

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
    if (!output_path || target_frames == 0 || fps == 0) {
        std::fprintf(stderr, "gpr_libcamera_app: --output, --frames > 0, and --fps > 0 are required\n");
        cm->stop();
        return 1;
    }

    std::shared_ptr<libcamera::Camera> camera = cm->cameras()[0];
    if (camera->acquire() != 0) {
        std::fprintf(stderr, "gpr_libcamera_app: failed to acquire camera %s\n", camera->id().c_str());
        cm->stop();
        return 1;
    }

    /* Request Raw + small Viewfinder so PiSP IPA runs live AE/AGC and AWB stats. */
    auto config = camera->generateConfiguration({
        libcamera::StreamRole::Raw,
        libcamera::StreamRole::Viewfinder
    });
    if (!config || config->empty()) {
        std::fprintf(stderr, "gpr_libcamera_app: camera does not expose Raw+Viewfinder stream roles\n");
        camera->release();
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

    /* Detect native max sensor bit depth from advertised raw stream formats before validate(). */
    uint32_t native_sensor_bits = 0;
    for (const auto &pf : stream_cfg.formats().pixelformats()) {
        const std::string s = pf.toString();
        if (s.find("16") != std::string::npos && native_sensor_bits < 16) native_sensor_bits = 16;
        else if (s.find("14") != std::string::npos && native_sensor_bits < 14) native_sensor_bits = 14;
        else if (s.find("12") != std::string::npos && native_sensor_bits < 12) native_sensor_bits = 12;
        else if (s.find("10") != std::string::npos && native_sensor_bits < 10) native_sensor_bits = 10;
    }
    if (native_sensor_bits == 0) native_sensor_bits = 12;

    /* Negotiate an uncompressed Bayer format (Pi 5 RP1 defaults to PISP_COMP1 on CSI2P). */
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
            /* Accept even if validate() adjusted CFA order for sensor H/V flip (e.g. SRGGB16 -> SBGGR16). */
            if (map_pixel_format(stream_cfg.pixelFormat, &mapped)) {
                found_fmt = true;
                return;
            }
        }
    };
    try_pick(prefer_12bit);
    if (!found_fmt) try_pick(!prefer_12bit);

    if (!found_fmt) {
        std::fprintf(stderr, "gpr_libcamera_app: could not negotiate uncompressed Bayer format (got %s)\n",
                     stream_cfg.pixelFormat.toString().c_str());
        config.reset();
        camera->release();
        camera.reset();
        cm->stop();
        return 1;
    }
    if (camera->configure(config.get()) != 0) {
        std::fprintf(stderr, "gpr_libcamera_app: camera->configure() failed\n");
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

    FileSink sink;
    sink.fd = ::open(output_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (sink.fd < 0) {
        std::fprintf(stderr, "gpr_libcamera_app: failed to create %s exclusively\n", output_path);
        config.reset();
        camera->release();
        camera.reset();
        cm->stop();
        return 1;
    }

    std::string clip_meta = std::string("{\"camera_id\":\"") + camera_id_str +
                            "\",\"pixel_format\":\"" + negotiated_pf_str +
                            "\",\"native_sensor_bits\":" + std::to_string(native_sensor_bits) +
                            ",\"sample_bits\":" + std::to_string(output_sample_bits) +
                            ",\"width\":" + std::to_string(raw_width) +
                            ",\"height\":" + std::to_string(raw_height) +
                            ",\"adapter\":\"gpr_libcamera_app\"}";
    if (clip_meta_path) {
        FILE *mf = std::fopen(clip_meta_path, "rb");
        if (mf) {
            std::fseek(mf, 0, SEEK_END);
            long sz = std::ftell(mf);
            std::fseek(mf, 0, SEEK_SET);
            if (sz > 0 && sz <= GPR_GVID_METADATA_LIMIT) {
                clip_meta.resize((size_t)sz);
                if (std::fread(&clip_meta[0], 1, (size_t)sz, mf) != (size_t)sz) clip_meta.clear();
            }
            std::fclose(mf);
        }
    }

    gpr_capture_config cap_cfg{};
    cap_cfg.video.width = raw_width;
    cap_cfg.video.height = raw_height;
    cap_cfg.video.fps_num = fps;
    cap_cfg.video.fps_den = 1;
    cap_cfg.video.quality = quality;
    cap_cfg.video.sample_bits = output_sample_bits;
    std::memcpy(cap_cfg.video.cfa, mapped.cfa, 4);
    cap_cfg.stride_bytes = (mapped.packed_csi2p || shift_16_to_12) ? (raw_width * 2U) : raw_stride;
    cap_cfg.max_inflight = queue_depth;
    cap_cfg.workspace_bytes = 256ULL * 1024 * 1024;
    cap_cfg.metadata = clip_meta.data();
    cap_cfg.metadata_size = clip_meta.size();

    gpr_capture_callbacks cb{};
    cb.user = &sink;
    cb.write = FileSink::write_cb;

    gpr_capture *cap = nullptr;
    if (gpr_capture_create_with_codec(&cap_cfg, codec_fourcc, &cb, &cap) != GPR_CAPTURE_OK || !cap) {
        std::fprintf(stderr, "gpr_libcamera_app: gpr_capture_create_with_codec failed\n");
        ::close(sink.fd);
        config.reset();
        camera->release();
        camera.reset();
        cm->stop();
        return 1;
    }

    auto allocator = std::make_unique<libcamera::FrameBufferAllocator>(camera);
    libcamera::Stream *raw_stream = stream_cfg.stream();
    libcamera::Stream *vf_stream = (config->size() > 1) ? config->at(1).stream() : nullptr;
    if (allocator->allocate(raw_stream) < 0 || (vf_stream && allocator->allocate(vf_stream) < 0)) {
        std::fprintf(stderr, "gpr_libcamera_app: FrameBufferAllocator failed\n");
        gpr_capture_destroy(cap);
        ::close(sink.fd);
        allocator.reset();
        config.reset();
        camera->release();
        camera.reset();
        cm->stop();
        return 1;
    }

    const auto &raw_bufs = allocator->buffers(raw_stream);
    size_t n_reqs = raw_bufs.size();
    if (vf_stream) {
        size_t vf_n = allocator->buffers(vf_stream).size();
        if (vf_n < n_reqs) n_reqs = vf_n;
    }
    std::vector<std::unique_ptr<libcamera::Request>> requests;
    for (size_t i = 0; i < n_reqs; ++i) {
        auto req = camera->createRequest();
        if (!req || req->addBuffer(raw_stream, raw_bufs[i].get()) < 0 ||
            (vf_stream && req->addBuffer(vf_stream, allocator->buffers(vf_stream)[i].get()) < 0)) {
            std::fprintf(stderr, "gpr_libcamera_app: failed creating request\n");
            gpr_capture_destroy(cap);
            ::close(sink.fd);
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

    std::mutex done_mu;
    std::condition_variable done_cv;
    std::atomic<uint32_t> seen_frames{0};
    std::atomic<uint64_t> accepted{0};
    std::atomic<uint64_t> overruns{0};
    std::atomic<bool> stopping{false};
    int64_t last_exposure_us = 0;
    int32_t last_colour_temp_k = 0;
    float last_gain = 1.0f, last_cg_r = 2.0f, last_cg_b = 1.8f;

    std::vector<uint16_t> unpack_buf;
    if (mapped.packed_csi2p || shift_16_to_12) {
        unpack_buf.resize((size_t)raw_width * raw_height);
    }

    camera->requestCompleted.connect(camera.get(), [&](libcamera::Request *request) {
        if (request->status() == libcamera::Request::RequestCancelled || stopping.load()) return;

        uint32_t seq_idx = seen_frames.fetch_add(1);
        if (auto exp = request->metadata().get(libcamera::controls::ExposureTime)) last_exposure_us = *exp;
        if (auto ag = request->metadata().get(libcamera::controls::AnalogueGain)) last_gain = *ag;
        if (auto ct = request->metadata().get(libcamera::controls::ColourTemperature)) last_colour_temp_k = (int32_t)*ct;
        if (auto cg = request->metadata().get(libcamera::controls::ColourGains)) {
            if (cg->size() >= 2) { last_cg_r = (*cg)[0]; last_cg_b = (*cg)[1]; }
        }
        uint32_t black_16 = 4096U; /* IMX477 native black level = 256 in 12-bit = 4096 in 16-bit */
        if (auto sbl = request->metadata().get(libcamera::controls::SensorBlackLevels)) {
            if (!sbl->empty() && (*sbl)[0] > 0) black_16 = (uint32_t)(*sbl)[0];
        }
        uint32_t black_adu = (output_sample_bits == 16) ? black_16 : (black_16 >> (16 - output_sample_bits));

        if (seq_idx >= warmup_frames && accepted.load() < target_frames) {
            const auto &buffers = request->buffers();
            auto it = buffers.find(raw_stream);
            if (it != buffers.end()) {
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
                    std::string dng_meta = build_dng_raw_metadata(
                        raw_width, raw_height, output_sample_bits,
                        mapped.cfa, black_adu, last_cg_r, last_cg_b);
                    char hdr_json[320];
                    std::snprintf(hdr_json, sizeof(hdr_json),
                        "{\"sensor_sequence\":%u,\"sensor_timestamp_ns\":%llu,\"exposure_us\":%lld,"
                        "\"analogue_gain\":%.4f,\"colour_temperature_k\":%d,\"raw_metadata\":",
                        fb->metadata().sequence, (unsigned long long)ts_ns,
                        (long long)last_exposure_us, (double)last_gain, (int)last_colour_temp_k);
                    std::string fmeta = std::string(hdr_json) + dng_meta + "}";

                    gpr_capture_frame frame{};
                    frame.index = accepted.load();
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
                    int sub_rc = gpr_capture_submit(cap, &frame, 0);
                    if (sub_rc == GPR_CAPTURE_OK) accepted.fetch_add(1);
                    else if (sub_rc == GPR_CAPTURE_BUSY) overruns.fetch_add(1);
                    ::munmap(addr, map_len);
                }
            }
        }

        if (accepted.load() >= target_frames) {
            stopping.store(true);
            std::lock_guard<std::mutex> lk(done_mu);
            done_cv.notify_all();
            return;
        }
        request->reuse(libcamera::Request::ReuseBuffers);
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
        gpr_capture_destroy(cap);
        ::close(sink.fd);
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
        done_cv.wait(lk, [&] { return stopping.load(); });
    }
    camera->stop();
    camera->requestCompleted.disconnect(camera.get());
    int rc = gpr_capture_finish(cap);
    auto t1 = std::chrono::steady_clock::now();
    double elapsed_s = std::chrono::duration<double>(t1 - t0).count();

    gpr_capture_stats stats{};
    gpr_capture_get_stats(cap, &stats);
    gpr_capture_destroy(cap);
    ::fsync(sink.fd);
    ::close(sink.fd);

    /* Release all libcamera buffers/handles before stopping CameraManager. */
    requests.clear();
    allocator.reset();
    config.reset();
    camera->release();
    camera.reset();
    cm->stop();

    std::printf("{\"schema\":\"gpr.libcamera_capture.v1\",\"camera_id\":\"%s\",\"pixel_format\":\"%s\","
                "\"width\":%u,\"height\":%u,\"sample_bits\":%u,\"cfa\":\"%s\",\"codec\":\"%.4s\","
                "\"written\":%llu,\"overruns\":%llu,\"warmup_frames\":%u,\"elapsed_s\":%.3f,"
                "\"exposure_us\":%lld,\"analogue_gain\":%.3f,\"colour_temperature_k\":%d,"
                "\"colour_gains\":[%.3f,%.3f],\"payload_bytes\":%llu,\"error\":%d}\n",
                camera_id_str.c_str(), negotiated_pf_str.c_str(),
                raw_width, raw_height, output_sample_bits, mapped.cfa, codec_fourcc,
                (unsigned long long)stats.written, (unsigned long long)overruns.load(),
                warmup_frames, elapsed_s, (long long)last_exposure_us, (double)last_gain,
                (int)last_colour_temp_k, (double)last_cg_r, (double)last_cg_b,
                (unsigned long long)stats.payload_bytes, rc);
    return rc == 0 ? 0 : 1;
}
