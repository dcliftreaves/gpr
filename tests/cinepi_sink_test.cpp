/* SPDX-License-Identifier: Apache-2.0 OR MIT */
#include "gpr_cinepi_sink.hpp"
#include "gpr_gvid_reader.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct FileReader {
    std::FILE *f = nullptr;
    static ptrdiff_t cb(void *user, uint8_t *dst, size_t n) {
        std::FILE *fp = static_cast<FileReader *>(user)->f;
        size_t r = std::fread(dst, 1, n, fp);
        if (r == 0 && std::ferror(fp)) return -1;
        return (ptrdiff_t)r;
    }
};

static bool test_codec(const char *codec_name, const char expected_fourcc[4]) {
    const uint32_t W = 64, H = 48;
    std::string path = std::string("cinepi_sink_") + codec_name + ".gvid";
    std::remove(path.c_str());

    std::vector<uint16_t> byr2((size_t)W * H);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            uint16_t v12 = (uint16_t)(256U + ((x * 23U + y * 19U) & 2047U));
            byr2[(size_t)y * W + x] = (uint16_t)(v12 << 4); /* Pi 5 RP1 SBGGR16 left-shifted 12-bit */
        }
    }

    gpr::cinepi::GvidRawSink sink;
    if (!sink.open(path, W, H, "BGGR", 24, 1, codec_name, 12, 4, 3, "{\"rig\":\"CinePi-V2\"}")) {
        std::fprintf(stderr, "cinepi_sink_test: failed opening %s\n", codec_name);
        return false;
    }

    for (uint32_t f = 0; f < 4; ++f) {
        gpr::cinepi::FrameTelemetry tel{};
        tel.timestamp_ns = 1000000000ULL + (uint64_t)f * 41666667ULL;
        tel.exposure_us = 20833;
        tel.analogue_gain = 2.0f;
        tel.colour_temperature_k = 5600;
        if (sink.submit_pisp_byr2_16_as_12(byr2.data(), W * 2U, tel, 5000U) != GPR_CAPTURE_OK) {
            std::fprintf(stderr, "cinepi_sink_test: submit failed on %s frame %u\n", codec_name, f);
            return false;
        }
    }

    gpr_capture_stats st{};
    if (sink.close(&st) != 0 || st.written != 4 || sink.overruns() != 0) {
        std::fprintf(stderr, "cinepi_sink_test: close/stats mismatch on %s\n", codec_name);
        return false;
    }

    FileReader rd{};
    rd.f = std::fopen(path.c_str(), "rb");
    if (!rd.f) return false;
    gpr_gvid_reader *gr = nullptr;
    if (gpr_gvid_reader_create(&FileReader::cb, &rd, 0, &gr) != 0 || !gr) {
        std::fclose(rd.f);
        return false;
    }
    gpr_gvid_stream_info info{};
    gpr_gvid_reader_info(gr, &info);
    bool header_ok = (info.version == 3 && info.video.width == W && info.video.height == H &&
                      std::memcmp(info.codec, expected_fourcc, 4) == 0);

    uint32_t count = 0;
    gpr_gvid_frame_view fv{};
    int step = 0;
    while ((step = gpr_gvid_reader_next(gr, &fv)) == GPR_GVID_FRAME) {
        count++;
    }
    bool done_ok = (step == GPR_GVID_DONE && gpr_gvid_reader_end_verified(gr) != 0 && count == 4);
    gpr_gvid_reader_close(gr);
    std::fclose(rd.f);
    std::remove(path.c_str());
    return header_ok && done_ok;
}

} // namespace

int main() {
    if (!test_codec("an02", "AN02")) return 1;
    if (!test_codec("an01", "AN01")) return 1;
    if (!test_codec("bl01", "BL01")) return 1;
    return 0;
}
