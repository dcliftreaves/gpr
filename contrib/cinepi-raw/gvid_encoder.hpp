/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Upstream-ready drop-in GVID RAW encoder adapter for cinepi/cinepi-raw.
 *
 * Usage inside cinepi-raw (replaces per-frame dng_save() bursts with a single
 * crash-proof .gvid file using AN02 Wavelet-Anscombe, AN01, BL01, or VC-5):
 *
 *   1. Install the GPR SDK .deb on your Pi 5:
 *        ./tools/install_pi_hq.sh --build-deb
 *        sudo dpkg -i build-pi-cam/gpr-*.deb
 *   2. Copy this header into cinepi-raw/encoder/gvid_encoder.hpp
 *   3. Link libgpr_video + libgpr_gvid + libvc5_encoder in cinepi-raw/CMakeLists.txt
 *   4. Instantiate GvidCinePiEncoder when codec is "gvid-an02", "gvid-bl01", etc.
 */
#ifndef CINEPI_GVID_ENCODER_HPP
#define CINEPI_GVID_ENCODER_HPP

#include <gpr/gpr_cinepi_sink.hpp>

#include <cstdint>
#include <string>

namespace cinepi {

struct GvidEncoderOptions {
    std::string output_path;      /* e.g. /media/RAW/CINEPI_0001.gvid */
    std::string codec = "an02";   /* an02 (recommended), an01, bl01, vc5 */
    uint32_t width = 2028;
    uint32_t height = 1520;
    char cfa[4] = {'B', 'G', 'G', 'R'};
    uint32_t fps_num = 24;
    uint32_t fps_den = 1;
    uint32_t sample_bits = 12;
    uint32_t queue_depth = 12;
    float step_sigma = 0.75f;     /* 0.50 = archival, 0.75 = balanced, 1.00 = 4K SD-card safe */
    std::string clip_metadata_json;
};

class GvidCinePiEncoder {
public:
    GvidCinePiEncoder() = default;
    ~GvidCinePiEncoder() { Close(); }

    bool Open(const GvidEncoderOptions &opts) {
        opts_ = opts;
        return sink_.open(
            opts.output_path,
            opts.width,
            opts.height,
            opts.cfa,
            opts.fps_num,
            opts.fps_den,
            opts.codec,
            opts.sample_bits,
            opts.queue_depth,
            3,
            opts.clip_metadata_json);
    }

    /* Submit a raw libcamera / PiSP 16-bit-unpacked Bayer frame (e.g. SBGGR16 / SRGGB16).
     * Automatically shifts PiSP 16-bit-left-aligned words when shift_right > 0. */
    bool EncodeFrameUnpacked16(const uint16_t *bayer_u16,
                               size_t row_stride_bytes,
                               int shift_right,
                               uint64_t timestamp_ns,
                               int64_t exposure_us,
                               float analogue_gain,
                               int32_t colour_temp_k,
                               float cg_r,
                               float cg_b,
                               uint32_t black_level_adu = 256) {
        gpr::cinepi::FrameTelemetry tel{};
        tel.timestamp_ns = timestamp_ns;
        tel.exposure_us = exposure_us;
        tel.analogue_gain = analogue_gain;
        tel.colour_temperature_k = colour_temp_k;
        tel.cg_r = cg_r;
        tel.cg_b = cg_b;
        tel.black_level_adu = black_level_adu;
        tel.step_sigma = opts_.step_sigma;
        return sink_.submit_unpacked_u16(bayer_u16, row_stride_bytes, shift_right, tel);
    }

    /* Submit a tightly-packed MIPI CSI-2 RAW12 buffer directly (zero intermediate copy). */
    bool EncodeFrameMipi12(const uint8_t *mipi12_buf,
                           size_t row_stride_bytes,
                           uint64_t timestamp_ns,
                           int64_t exposure_us,
                           float analogue_gain,
                           int32_t colour_temp_k,
                           float cg_r,
                           float cg_b,
                           uint32_t black_level_adu = 256) {
        gpr::cinepi::FrameTelemetry tel{};
        tel.timestamp_ns = timestamp_ns;
        tel.exposure_us = exposure_us;
        tel.analogue_gain = analogue_gain;
        tel.colour_temperature_k = colour_temp_k;
        tel.cg_r = cg_r;
        tel.cg_b = cg_b;
        tel.black_level_adu = black_level_adu;
        tel.step_sigma = opts_.step_sigma;
        return sink_.submit_mipi_raw12(mipi12_buf, row_stride_bytes, tel);
    }

    void Close() { sink_.close(); }

    uint64_t AcceptedFrames() const { return sink_.accepted_frames(); }
    uint64_t Overruns() const { return sink_.overruns(); }

private:
    GvidEncoderOptions opts_{};
    gpr::cinepi::GvidRawSink sink_{};
};

} // namespace cinepi

#endif // CINEPI_GVID_ENCODER_HPP
