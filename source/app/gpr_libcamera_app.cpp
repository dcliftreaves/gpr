/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Reference libcamera -> gpr_capture adapter for Linux / Raspberry Pi 5.
 *
 * Negotiates a raw Bayer stream via libcamera, unpacks CSI-2/packed formats to
 * tightly packed 16-bit LE words when needed, preserves hardware sensor
 * timestamps and sequence numbers, and feeds the bounded gpr_capture API.
 * Starts with the copied-buffer path for deterministic request recycling.
 *
 * Build on Raspberry Pi 5 (once libcamera-dev is installed):
 *   cmake -S . -B build-libcam -DGPR_ENABLE_VIDEO=ON -DGPR_BUILD_LIBCAMERA_APP=ON
 */
#include "gpr_capture.h"
#include "gpr_gvid.h"

#include <libcamera/libcamera.h>
#include <libcamera/control_ids.h>

#include <atomic>
#include <chrono>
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

namespace {

struct RawFormatMap {
    libcamera::PixelFormat fmt;
    const char *cfa;
    uint32_t sample_bits;
    bool packed_csi2p;
};

static bool map_pixel_format(const libcamera::PixelFormat &fmt, RawFormatMap *out) {
    using namespace libcamera::formats;
    const RawFormatMap table[] = {
        { SRGGB12, "RGGB", 12, false }, { SGBRG12, "GBRG", 12, false },
        { SGRBG12, "GRBG", 12, false }, { SBGGR12, "BGGR", 12, false },
        { SRGGB14, "RGGB", 14, false }, { SGBRG14, "GBRG", 14, false },
        { SGRBG14, "GRBG", 14, false }, { SBGGR14, "BGGR", 14, false },
        { SRGGB16, "RGGB", 16, false }, { SGBRG16, "GBRG", 16, false },
        { SGRBG16, "GRBG", 16, false }, { SBGGR16, "BGGR", 16, false },
        { SRGGB12_CSI2P, "RGGB", 12, true }, { SGBRG12_CSI2P, "GBRG", 12, true },
        { SGRBG12_CSI2P, "GRBG", 12, true }, { SBGGR12_CSI2P, "BGGR", 12, true },
    };
    for (const auto &entry : table) {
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
    uint32_t fps = 24;
    uint32_t quality = 3;
    uint32_t queue_depth = 8;
    uint32_t req_width = 0, req_height = 0;

    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--output") && i + 1 < argc) output_path = argv[++i];
        else if (!std::strcmp(argv[i], "--codec") && i + 1 < argc) codec_arg = argv[++i];
        else if (!std::strcmp(argv[i], "--clip-metadata") && i + 1 < argc) clip_meta_path = argv[++i];
        else if (!std::strcmp(argv[i], "--width") && i + 1 < argc) req_width = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--height") && i + 1 < argc) req_height = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--frames") && i + 1 < argc) target_frames = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--fps") && i + 1 < argc) fps = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--quality") && i + 1 < argc) quality = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--queue") && i + 1 < argc) queue_depth = (uint32_t)std::strtoul(argv[++i], nullptr, 10);
        else if (!std::strcmp(argv[i], "--help")) {
            std::printf("usage: gpr_libcamera_app --output clip.gvid [--codec an01|vc5|bl01] [--width W --height H] [--frames 120] [--fps 24] [--quality 3] [--queue 8] [--clip-metadata meta.json]\n");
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
    if (!output_path) {
        std::fprintf(stderr, "gpr_libcamera_app: --output clip.gvid is required\n");
        cm->stop();
        return 1;
    }

    std::shared_ptr<libcamera::Camera> camera = cm->cameras()[0];
    if (camera->acquire() != 0) {
        std::fprintf(stderr, "gpr_libcamera_app: failed to acquire camera %s\n", camera->id().c_str());
        cm->stop();
        return 1;
    }

    auto config = camera->generateConfiguration({ libcamera::StreamRole::Raw });
    if (!config || config->empty()) {
        std::fprintf(stderr, "gpr_libcamera_app: camera does not expose a Raw stream role\n");
        camera->release();
        cm->stop();
        return 1;
    }

    libcamera::StreamConfiguration &stream_cfg = config->at(0);
    if (req_width > 0 && req_height > 0) {
        stream_cfg.size.width = req_width;
        stream_cfg.size.height = req_height;
    }
    config->validate();
    RawFormatMap mapped{};
    if (!map_pixel_format(stream_cfg.pixelFormat, &mapped)) {
        std::fprintf(stderr, "gpr_libcamera_app: unsupported libcamera RAW format %s\n",
                     stream_cfg.pixelFormat.toString().c_str());
        camera->release();
        cm->stop();
        return 1;
    }
    if (camera->configure(config.get()) != 0) {
        std::fprintf(stderr, "gpr_libcamera_app: camera->configure() failed\n");
        camera->release();
        cm->stop();
        return 1;
    }

    FileSink sink;
    sink.fd = ::open(output_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (sink.fd < 0) {
        std::fprintf(stderr, "gpr_libcamera_app: failed to create %s exclusively\n", output_path);
        camera->release();
        cm->stop();
        return 1;
    }

    std::string clip_meta = std::string("{\"camera_id\":\"") + camera->id() +
                            "\",\"pixel_format\":\"" + stream_cfg.pixelFormat.toString() +
                            "\",\"adapter\":\"gpr_libcamera_app\"}";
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
    cap_cfg.video.width = stream_cfg.size.width;
    cap_cfg.video.height = stream_cfg.size.height;
    cap_cfg.video.fps_num = fps;
    cap_cfg.video.fps_den = 1;
    cap_cfg.video.quality = quality;
    cap_cfg.video.sample_bits = mapped.sample_bits;
    std::memcpy(cap_cfg.video.cfa, mapped.cfa, 4);
    cap_cfg.stride_bytes = mapped.packed_csi2p ? (stream_cfg.size.width * 2U) : stream_cfg.stride;
    cap_cfg.max_inflight = queue_depth;
    cap_cfg.workspace_bytes = 256ULL * 1024 * 1024;
    cap_cfg.metadata = clip_meta.data();
    cap_cfg.metadata_size = clip_meta.size();

    gpr_capture_callbacks cb{};
    cb.user = &sink;
    cb.write = FileSink::write_cb;

    gpr_capture *cap = nullptr;
    if (gpr_capture_create_with_codec(&cap_cfg, codec_fourcc, &cb, &cap) != GPR_CAPTURE_OK || !cap) {
        std::fprintf(stderr, "gpr_libcamera_app: gpr_capture_create failed\n");
        ::close(sink.fd);
        camera->release();
        cm->stop();
        return 1;
    }

    libcamera::FrameBufferAllocator allocator(camera);
    libcamera::Stream *stream = stream_cfg.stream();
    if (allocator.allocate(stream) < 0) {
        std::fprintf(stderr, "gpr_libcamera_app: FrameBufferAllocator failed\n");
        gpr_capture_destroy(cap);
        ::close(sink.fd);
        camera->release();
        cm->stop();
        return 1;
    }

    std::vector<std::unique_ptr<libcamera::Request>> requests;
    for (const auto &buf : allocator.buffers(stream)) {
        auto req = camera->createRequest();
        if (!req || req->addBuffer(stream, buf.get()) < 0) {
            std::fprintf(stderr, "gpr_libcamera_app: failed creating request\n");
            gpr_capture_destroy(cap);
            ::close(sink.fd);
            camera->release();
            cm->stop();
            return 1;
        }
        requests.push_back(std::move(req));
    }

    std::mutex done_mu;
    std::condition_variable done_cv;
    std::atomic<uint32_t> captured{0};
    std::atomic<uint64_t> accepted{0};
    std::atomic<uint64_t> overruns{0};
    std::vector<uint16_t> unpack_buf;
    if (mapped.packed_csi2p) {
        unpack_buf.resize((size_t)stream_cfg.size.width * stream_cfg.size.height);
    }

    camera->requestCompleted.connect(camera.get(), [&](libcamera::Request *request) {
        if (request->status() == libcamera::Request::RequestCancelled) return;
        const auto &buffers = request->buffers();
        auto it = buffers.find(stream);
        if (it != buffers.end()) {
            const libcamera::FrameBuffer *fb = it->second;
            const auto &plane = fb->planes()[0];
            void *addr = ::mmap(nullptr, plane.length, PROT_READ, MAP_SHARED, plane.fd.get(), 0);
            if (addr != MAP_FAILED) {
                uint64_t ts_ns = fb->metadata().timestamp;
                if (auto st = request->metadata().get(libcamera::controls::SensorTimestamp)) {
                    ts_ns = (uint64_t)*st;
                }
                char fmeta[256];
                int flen = std::snprintf(fmeta, sizeof(fmeta),
                    "{\"sensor_sequence\":%u,\"sensor_timestamp_ns\":%llu}",
                    fb->metadata().sequence, (unsigned long long)ts_ns);

                gpr_capture_frame frame{};
                frame.index = accepted.load();
                frame.timestamp_ns = ts_ns;
                frame.metadata = fmeta;
                frame.metadata_size = (size_t)flen;
                if (mapped.packed_csi2p) {
                    unpack_csi2p_12(static_cast<const uint8_t *>(addr), stream_cfg.stride,
                                    unpack_buf.data(), stream_cfg.size.width, stream_cfg.size.height);
                    frame.data = unpack_buf.data();
                    frame.size_bytes = unpack_buf.size() * sizeof(uint16_t);
                } else {
                    frame.data = addr;
                    frame.size_bytes = plane.length;
                }
                int sub_rc = gpr_capture_submit(cap, &frame, 0);
                if (sub_rc == GPR_CAPTURE_OK) accepted.fetch_add(1);
                else if (sub_rc == GPR_CAPTURE_BUSY) overruns.fetch_add(1);
                ::munmap(addr, plane.length);
            }
        }
        uint32_t count = ++captured;
        if (count < target_frames) {
            request->reuse(libcamera::Request::ReuseBuffers);
            camera->queueRequest(request);
        } else {
            std::lock_guard<std::mutex> lk(done_mu);
            done_cv.notify_all();
        }
    });

    camera->start();
    for (auto &req : requests) camera->queueRequest(req.get());
    {
        std::unique_lock<std::mutex> lk(done_mu);
        done_cv.wait(lk, [&] { return captured.load() >= target_frames; });
    }
    camera->stop();
    int rc = gpr_capture_finish(cap);
    gpr_capture_stats stats{};
    gpr_capture_get_stats(cap, &stats);
    gpr_capture_destroy(cap);
    ::fsync(sink.fd);
    ::close(sink.fd);
    camera->release();
    cm->stop();

    std::printf("{\"schema\":\"gpr.libcamera_capture.v1\",\"written\":%llu,\"overruns\":%llu,\"error\":%d}\n",
                (unsigned long long)stats.written, (unsigned long long)overruns.load(), rc);
    return rc == 0 ? 0 : 1;
}
