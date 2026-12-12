# Drop-In GVID (`AN02` / `BL01`) Integration for `cinepi/cinepi-raw`

This directory contains an upstream-ready drop-in adapter ([`gvid_encoder.hpp`](gvid_encoder.hpp)) that lets **`cinepi/cinepi-raw`** record single-file, crash-proof `.gvid` RAW video alongside or instead of multi-file CinemaDNG sequences.

## Why Add `GVID` + `AN02` to `cinepi-raw`?

Measured directly on official **CinePi V2 4K IMX585 (`3872×2180`, 12-bit RGGB @ 24 fps)** CinemaDNG footage (`CINEPI_24-05-07_2015_C00048.zip`, measured sensor noise `σ = 2.26 ADU`):

| Format / Codec | Files per Take | 4K 24 fps Rate | vs CinePi LJ92 | vs 12-bit Uncomp. | PSNR | DC Bias |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| Uncompressed 12-bit CinemaDNG | 1,440 / min | `303.9 MB/s` | `0.53×` | `1.00×` | `∞` | `0.000` |
| CinePi V2 LJ92 CinemaDNG | 1,440 / min | `161.1 MB/s` | `1.00×` | `1.89×` | `∞` | `0.000` |
| **`GVID BL01`** (lossless) | **1 `.gvid`** | `165.2 MB/s` | `0.98×` | `1.84×` | **`∞`** | **`0.000`** |
| **`GVID AN02` (`0.50σ`)** | **1 `.gvid`** | **`106.9 MB/s`** | **`1.51×`** | **`2.84×`** | **`66.81 dB`** | `-0.021` |
| **`GVID AN02` (`0.75σ`)** | **1 `.gvid`** | **`87.3 MB/s`** | **`1.84×`** | **`3.48×`** | **`63.16 dB`** | `+0.093` |
| **`GVID AN02` (`1.00σ`)** | **1 `.gvid`** | **`75.0 MB/s`** | **`2.15×`** | **`4.05×`** | **`60.64 dB`** | `+0.085` |

On **Raspberry Pi 5 + IMX477 (2028×1520 @ 24 fps)**, live `AN02` records at **`15.9 MB/s` (`0` overruns)** — SD-card safe, single file, power-cut recoverable (`gpr_cam.py recover`), and zero-copy mountable as CinemaDNG in DaVinci Resolve (`gpr_cam.py mount`).

## 3-Step Integration into `cinepi/cinepi-raw`

### 1. Build & Install the GPR `.deb` on Raspberry Pi 5
```sh
./tools/install_pi_hq.sh --build-deb
sudo dpkg -i build-pi-cam/gpr-*.deb
```

### 2. Link `gpr_video` in `cinepi-raw/CMakeLists.txt`
```cmake
find_library(GPR_VIDEO_LIB gpr_video REQUIRED)
find_library(GPR_GVID_LIB  gpr_gvid  REQUIRED)
find_library(VC5_ENC_LIB   vc5_encoder REQUIRED)
find_library(VC5_COM_LIB   vc5_common  REQUIRED)
find_library(GPR_COM_LIB   common      REQUIRED)

target_link_libraries(cinepi-raw PRIVATE
    ${GPR_VIDEO_LIB} ${GPR_GVID_LIB} ${VC5_ENC_LIB} ${VC5_COM_LIB} ${GPR_COM_LIB} pthread
)
```

### 3. Wire `gvid_encoder.hpp` into `cinepi-raw/encoder/`
Copy [`gvid_encoder.hpp`](gvid_encoder.hpp) into `cinepi-raw/encoder/gvid_encoder.hpp` and instantiate `cinepi::GvidCinePiEncoder` when the user selects `compression=an02` (or `bl01` / `vc5`) via CLI or Redis:

```cpp
#include "encoder/gvid_encoder.hpp"

cinepi::GvidEncoderOptions gopt;
gopt.output_path = clip_dir + "/" + clip_name + ".gvid";
gopt.codec = "an02";
gopt.width = info.width;
gopt.height = info.height;
gopt.fps_num = options->framerate;
gopt.step_sigma = 0.75f;
gvid_enc.Open(gopt);

// Inside raw frame callback:
gvid_enc.EncodeFrameUnpacked16(
    reinterpret_cast<const uint16_t *>(mem), info.stride, /*shift_right=*/4,
    timestamp_ns, exposure_us, analogue_gain, colour_temp_k, cg_r, cg_b);
```

## Instant Test Without Rebuilding `cinepi-raw`
Already have folders of CinePi CinemaDNG `.dng` files? Compress and test them immediately:
```sh
python3 tools/gpr_cam.py ingest ./CINEPI_24-05-10_1545_C00001 --output clip.gvid --codec an02 --step-sigma 0.75
python3 tools/gpr_cam.py mount clip.gvid /tmp/Resolve_Mount
python3 tools/gpr_cam.py render clip.gvid --output clip_filmic.mov --transfer filmic
```
