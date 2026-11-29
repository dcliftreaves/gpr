/*! @file gpr_tuning_info.h
 *
 *  @brief Declaration of gpr_tuning_info object and associated functions
 *
 *  GPR API can be invoked by simply including this header file.
 *  This file includes all other header files that are needed.
 *
 *  (C) Copyright 2018 GoPro Inc (http://gopro.com/).
 *
 *  Licensed under either:
 *  - Apache License, Version 2.0, http://www.apache.org/licenses/LICENSE-2.0
 *  - MIT license, http://opensource.org/licenses/MIT
 *  at your option.
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */

#ifndef GPR_TUNING_INFO_H
#define GPR_TUNING_INFO_H

#include "gpr_platform.h"

#ifdef __cplusplus
    extern "C" {
#endif
        
    typedef enum
    {
        RAW_CHANNEL_RED = 0,
        
        RAW_CHANNEL_GREEN_EVEN = 1,
        
        RAW_CHANNEL_GREEN_ODD = 2,
        
        RAW_CHANNEL_BLUE = 3,
        
    } GPR_RAW_CHANNEL;

    typedef enum
    {
        PIXEL_FORMAT_RGGB_12 = 0,                           // RGGB 12bit pixels packed into 16bits

        PIXEL_FORMAT_RGGB_12P = 1,                          // RGGB 12bit pixels packed into 12bits
        
        PIXEL_FORMAT_RGGB_14 = 2,                           // RGGB 14bit pixels packed into 16bits
        
        PIXEL_FORMAT_GBRG_12 = 3,                           // GBRG 12bit pixels packed into 16bits
        
        PIXEL_FORMAT_GBRG_12P = 4,                          // GBRG 12bit pixels packed into 12bits
        /* Word-packed additions: existing values and structure layout stay stable. */
        PIXEL_FORMAT_RGGB_16 = 5,
        PIXEL_FORMAT_GBRG_16 = 6,
        PIXEL_FORMAT_GBRG_14 = 7,
        PIXEL_FORMAT_GRBG_12 = 8,
        PIXEL_FORMAT_GRBG_14 = 9,
        PIXEL_FORMAT_GRBG_16 = 10,
        PIXEL_FORMAT_BGGR_12 = 11,
        PIXEL_FORMAT_BGGR_14 = 12,
        PIXEL_FORMAT_BGGR_16 = 13,
        
    } GPR_PIXEL_FORMAT;

    typedef enum
    {
        ORIENTATION_NORMAL      = 0,
        
        ORIENTATION_MIRROR      = 4,
        
        ORIENTATION_DEFAULT     = ORIENTATION_MIRROR,
        
    } GPR_ORIENTATION;

    typedef struct
    {
        /* Color-site values: green in the red row and green in the blue row.
         * SDK metadata read/write maps these to the selected physical CFA. */
        int32_t r_black;
        
        int32_t g_r_black;
        
        int32_t g_b_black;
        
        int32_t b_black;
        
    } gpr_static_black_level;

    typedef struct
    {
        uint16_t    iso_value;
        
        uint32_t    shutter_time;
        
    } gpr_auto_exposure_info;

    typedef struct
    {
        int32_t level_red;
        
        int32_t level_green_even;
        
        int32_t level_green_odd;
        
        int32_t level_blue;
        
    } gpr_saturation_level;

    typedef struct
    {
        float_t r_gain;
        
        float_t g_gain;
        
        float_t b_gain;
        
    } gpr_white_balance_gains;

    typedef struct
    {
        char        *buffers[4];
        
        uint32_t    size;
        
    } gpr_gain_map;

#define GPR_WARP_MAX_PLANES 3
#define GPR_NOISE_MAX_PLANES 4
#define GPR_CALIBRATION_V2_VERSION 2

    typedef struct
    {
        uint32_t    planes;                             // 0 = unset/legacy scalar; 1..4 = per-plane DNG NoiseProfile
        double      scale[GPR_NOISE_MAX_PLANES];
        double      offset[GPR_NOISE_MAX_PLANES];
    } gpr_noise_profile;

    /* Sized, versioned frame calibration structure for live camera adapters. */
    typedef struct
    {
        uint32_t            struct_size;                // Must equal sizeof(gpr_frame_calibration_v2)
        uint32_t            version;                    // GPR_CALIBRATION_V2_VERSION
        uint64_t            sequence_number;            // Hardware sensor frame sequence counter
        uint64_t            sensor_timestamp_ns;        // Monotonic sensor start-of-exposure timestamp
        uint64_t            exposure_time_ns;           // Actual exposure duration in nanoseconds
        float               analog_gain;
        float               digital_gain;
        float               aperture_fnumber;
        float               focal_length_mm;
        float               focus_distance_m;
        int32_t             sensor_temp_millic;
        gpr_noise_profile   noise_profile;
        char                profile_id[64];             // Null-terminated camera/lens calibration ID
    } gpr_frame_calibration_v2;

    // Full-fidelity representation of a DNG OpcodeList3 WarpRectilinear opcode:
    // r_src = r * (k0 + k1*r^2 + k2*r^4 + k3*r^6) + tangential terms, with r
    // normalized by the distance from center to the farthest corner (DNG spec).
    // Camera-original GoPro warps carry only per-plane k0 (chromatic aberration
    // scaling); synthesized lens-distortion profiles populate the higher terms.
    typedef struct
    {
        uint32_t    planes;                             // 0 = no warp present; 1 or 3 otherwise

        uint32_t    flags;                              // DNG opcode flags (1 = optional, 2 = skip for preview)

        double      center_x;                           // optical center, normalized [0..1]
        double      center_y;

        double      radial[GPR_WARP_MAX_PLANES][4];     // k0..k3 per plane

        double      tangential[GPR_WARP_MAX_PLANES][2];

    } gpr_warp_rectilinear;

    typedef struct
    {
        GPR_ORIENTATION         orientation;
        
        gpr_static_black_level  static_black_level;

        gpr_saturation_level    dgain_saturation_level;
        
        gpr_white_balance_gains wb_gains;
        
        gpr_auto_exposure_info  ae_info;
        
        double                  noise_scale;
        double                  noise_offset;
        
        double                  warp_red_coefficient;
        double                  warp_blue_coefficient;
        
        gpr_gain_map            gain_map;
        
        GPR_PIXEL_FORMAT        pixel_format;

        /* Appended in fork 0.2: retain the full measured optical calibration. */
        gpr_warp_rectilinear    warp;
        double baseline_exposure, baseline_noise, baseline_sharpness;
        /* Appended in nextgen: per-plane sensor noise profile for native capture callers. */
        gpr_noise_profile       noise_profile;
    } gpr_tuning_info;

    int32_t gpr_tuning_info_get_dgain_saturation_level(const gpr_tuning_info* x, GPR_RAW_CHANNEL channel);

    int gpr_warp_rectilinear_is_valid(const gpr_warp_rectilinear *warp);
    int gpr_warp_rectilinear_is_ca_only(const gpr_warp_rectilinear *warp);
    int gpr_noise_profile_is_valid(const gpr_noise_profile *noise);
    void gpr_frame_calibration_v2_set_defaults(gpr_frame_calibration_v2 *cal);
    int gpr_frame_calibration_v2_is_valid(const gpr_frame_calibration_v2 *cal);

    void gpr_tuning_info_set_defaults( gpr_tuning_info* x );

#ifdef __cplusplus
    }
#endif

#endif // GPR_TUNING_INFO_H
