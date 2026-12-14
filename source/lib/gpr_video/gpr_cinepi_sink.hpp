/* SPDX-License-Identifier: Apache-2.0 OR MIT */
/* Drop-in C++11 single-file RAW video (.gvid) output sink for CinePi / rpicam-apps.
 *
 * Replaces multi-file CinemaDNG dng_save() bursts with a single crash-proof GVID v3
 * stream supporting AN02 (Wavelet-Anscombe ~15.9 MB/s @ 2028x1520 24p), AN01, BL01,
 * and VC-5 with zero Adobe DNG SDK runtime dependency on the Raspberry Pi.
 */
#ifndef GPR_CINEPI_SINK_HPP
#define GPR_CINEPI_SINK_HPP

#include "gpr_capture.h"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace gpr {
namespace cinepi {

struct FrameTelemetry {
    uint64_t timestamp_ns = 0;
    int64_t exposure_us = 0;
    float analogue_gain = 1.0f;
    int32_t colour_temperature_k = 5000;
    float cg_r = 2.0f;
    float cg_b = 1.8f;
    uint32_t black_level_adu = 256;
    float step_sigma = 0.50f;
};

class GvidRawSink {
public:
    GvidRawSink() = default;
    ~GvidRawSink() { close(); }

    GvidRawSink(const GvidRawSink &) = delete;
    GvidRawSink &operator=(const GvidRawSink &) = delete;

    static bool parse_codec_fourcc(const std::string &name, char out4[4]) {
        std::string low = name;
        for (size_t i = 0; i < low.size(); ++i) {
            low[i] = (char)std::tolower((unsigned char)low[i]);
        }
        if (low == "an02") { std::memcpy(out4, "AN02", 4); return true; }
        if (low == "an03") { std::memcpy(out4, "AN03", 4); return true; }
        if (low == "an01") { std::memcpy(out4, "AN01", 4); return true; }
        if (low == "bl01") { std::memcpy(out4, "BL01", 4); return true; }
        if (low == "vc5")  { std::memcpy(out4, "VC5\0", 4); return true; }
        return false;
    }

    static gpr_anscombe_params imx477_anscombe(uint32_t width, uint32_t sample_bits,
                                               uint32_t black_adu, float analogue_gain,
                                               float step_sigma = 0.50f) {
        gpr_anscombe_params p{};
        const float g = (analogue_gain > 0.1f) ? analogue_gain : 1.0f;
        const float scale = (sample_bits > 12U) ? (float)(1U << (sample_bits - 12U)) : 1.0f;
        const bool full_12mp = (width > 2400U);
        const float alpha_1x = full_12mp ? 0.4180f : 0.0947f;
        const float r_slope  = full_12mp ? 0.7000f : 0.2600f;
        const float r_int    = full_12mp ? 0.8500f : 0.8200f;
        p.black_level = (uint16_t)black_adu;
        p.white_level = (uint16_t)((sample_bits >= 16U) ? 65535U : ((1U << sample_bits) - 1U));
        p.gain_alpha  = alpha_1x * g * scale;
        p.read_sigma  = (r_int + r_slope * g) * scale;
        p.step_sigma  = (step_sigma > 0.05f) ? step_sigma : 0.50f;
        return p;
    }

    bool open(const std::string &output_path,
              uint32_t width, uint32_t height,
              const char cfa[4],
              uint32_t fps_num = 24, uint32_t fps_den = 1,
              const std::string &codec = "an03",
              uint32_t sample_bits = 12,
              uint32_t queue_depth = 12,
              uint32_t vc5_quality = 3,
              const std::string &clip_metadata_json = "") {
        close();
        char c4[4]{};
        if (!parse_codec_fourcc(codec, c4) || !cfa) return false;

        fp_ = std::fopen(output_path.c_str(), "wb");
        if (!fp_) return false;

        gpr_capture_config cfg{};
        cfg.video.width = width;
        cfg.video.height = height;
        cfg.video.fps_num = fps_num ? fps_num : 24U;
        cfg.video.fps_den = fps_den ? fps_den : 1U;
        cfg.video.quality = vc5_quality;
        std::memcpy(cfg.video.cfa, cfa, 4);
        cfg.video.sample_bits = sample_bits;
        cfg.stride_bytes = width * 2U;
        cfg.max_inflight = (queue_depth >= 1U && queue_depth <= 16U) ? queue_depth : 12U;
        cfg.workspace_bytes = 0;
        if (!clip_metadata_json.empty()) {
            cfg.metadata = clip_metadata_json.data();
            cfg.metadata_size = clip_metadata_json.size();
        }

        gpr_capture_callbacks cb{};
        cb.user = this;
        cb.write = &GvidRawSink::write_cb;

        if (gpr_capture_create_with_codec(&cfg, c4, &cb, &cap_) != GPR_CAPTURE_OK || !cap_) {
            std::fclose(fp_);
            fp_ = nullptr;
            cap_ = nullptr;
            return false;
        }
        width_ = width;
        height_ = height;
        sample_bits_ = sample_bits;
        accepted_ = 0;
        overruns_ = 0;
        last_ts_ns_ = 0;
        unpack_buf_.resize((size_t)width * height);
        return true;
    }

    bool is_open() const { return cap_ != nullptr; }
    uint64_t accepted_frames() const { return accepted_; }
    uint64_t overruns() const { return overruns_; }

    /* Submit unpacked uint16_t Bayer pixels (stride_bytes >= width * 2). */
    int submit_unpacked_u16(const void *rows, uint32_t stride_bytes,
                            const FrameTelemetry &tel, uint32_t timeout_ms = 0,
                            const std::string &raw_metadata_json = "") {
        if (!cap_ || !rows) return GPR_CAPTURE_INVALID;
        const uint16_t *payload_ptr = nullptr;
        if (stride_bytes == width_ * 2U) {
            payload_ptr = static_cast<const uint16_t *>(rows);
        } else {
            const uint8_t *src = static_cast<const uint8_t *>(rows);
            for (uint32_t y = 0; y < height_; ++y) {
                std::memcpy(unpack_buf_.data() + (size_t)y * width_, src + (size_t)y * stride_bytes, (size_t)width_ * 2U);
            }
            payload_ptr = unpack_buf_.data();
        }
        return submit_packed_buffer(payload_ptr, tel, timeout_ms, raw_metadata_json);
    }

    /* Submit Raspberry Pi 5 RP1 CFE 16-bit left-shifted BYR2 (SBGGR16 -> native 12-bit >> 4). */
    int submit_pisp_byr2_16_as_12(const void *byr2_rows, uint32_t stride_bytes,
                                  const FrameTelemetry &tel, uint32_t timeout_ms = 0,
                                  const std::string &raw_metadata_json = "") {
        if (!cap_ || !byr2_rows || sample_bits_ != 12U) return GPR_CAPTURE_INVALID;
        const uint8_t *src = static_cast<const uint8_t *>(byr2_rows);
        for (uint32_t y = 0; y < height_; ++y) {
            const uint16_t *sr = reinterpret_cast<const uint16_t *>(src + (size_t)y * stride_bytes);
            uint16_t *dr = unpack_buf_.data() + (size_t)y * width_;
            for (uint32_t x = 0; x < width_; ++x) {
                dr[x] = (uint16_t)(sr[x] >> 4);
            }
        }
        return submit_packed_buffer(unpack_buf_.data(), tel, timeout_ms, raw_metadata_json);
    }

    int close(gpr_capture_stats *stats_out = nullptr) {
        if (!cap_) return 0;
        int rc = gpr_capture_finish(cap_);
        if (stats_out) {
            gpr_capture_get_stats(cap_, stats_out);
        }
        gpr_capture_destroy(cap_);
        cap_ = nullptr;
        if (fp_) {
            std::fflush(fp_);
            std::fclose(fp_);
            fp_ = nullptr;
        }
        return rc;
    }

private:
    static int write_cb(void *user, const uint8_t *bytes, size_t size) {
        GvidRawSink *self = static_cast<GvidRawSink *>(user);
        if (!self->fp_) return -1;
        return (std::fwrite(bytes, 1, size, self->fp_) == size) ? 0 : -1;
    }

    int submit_packed_buffer(const uint16_t *buf, const FrameTelemetry &tel,
                             uint32_t timeout_ms, const std::string &raw_metadata_json) {
        uint64_t ts = tel.timestamp_ns;
        if (accepted_ > 0 && ts <= last_ts_ns_) {
            ts = last_ts_ns_ + 1ULL;
        }
        gpr_anscombe_params ap = imx477_anscombe(
            width_, sample_bits_, tel.black_level_adu, tel.analogue_gain, tel.step_sigma);

        char hdr_buf[320];
        int n = std::snprintf(hdr_buf, sizeof(hdr_buf),
            "{\"sensor_timestamp_ns\":%llu,\"exposure_us\":%lld,\"analogue_gain\":%.4f,"
            "\"colour_temperature_k\":%d,\"colour_gains\":[%.3f,%.3f],"
            "\"noise_alpha_adu\":%.5f,\"noise_read_sigma_adu\":%.5f",
            (unsigned long long)ts, (long long)tel.exposure_us, (double)tel.analogue_gain,
            (int)tel.colour_temperature_k, (double)tel.cg_r, (double)tel.cg_b,
            (double)ap.gain_alpha, (double)ap.read_sigma);
        std::string meta(hdr_buf, (size_t)n);
        if (!raw_metadata_json.empty()) {
            meta += ",\"raw_metadata\":" + raw_metadata_json;
        }
        meta += "}";

        gpr_capture_frame frm{};
        frm.data = buf;
        frm.size_bytes = (size_t)width_ * height_ * sizeof(uint16_t);
        frm.index = accepted_;
        frm.timestamp_ns = ts;
        frm.metadata = meta.data();
        frm.metadata_size = meta.size();

        int rc = gpr_capture_submit_anscombe(cap_, &frm, &ap, timeout_ms);
        if (rc == GPR_CAPTURE_OK) {
            last_ts_ns_ = ts;
            accepted_++;
        } else if (rc == GPR_CAPTURE_BUSY) {
            overruns_++;
        }
        return rc;
    }

    std::FILE *fp_ = nullptr;
    gpr_capture *cap_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t sample_bits_ = 12;
    uint64_t accepted_ = 0;
    uint64_t overruns_ = 0;
    uint64_t last_ts_ns_ = 0;
    std::vector<uint16_t> unpack_buf_;
};

} // namespace cinepi
} // namespace gpr

#endif /* GPR_CINEPI_SINK_HPP */
