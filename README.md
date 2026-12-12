# GPR / GVID: Open-Source Single-File RAW Video for Embedded & Cinema Cameras

**Single-file, crash-proof, Apache-2.0 / MIT RAW video — real-time 4K on a $60 Raspberry Pi 5, zero royalties, direct export to DNG, ProRes, and ACES 2.0 AMF.**

CinemaDNG dumps 1,440 separate files per minute and chokes embedded storage. Every modern single-file replacement (BRAW, ProRes RAW, R3D, N-RAW/TicoRAW, X-OCN) is proprietary or royalty-bearing. **GPR/GVID** is the open, camera-native alternative built for independent cinema rigs (Raspberry Pi HQ / CinePi, Jetson, custom sensors), scientific capture, and medium-format bursts.

---

## Why Use GVID Over CinemaDNG or Proprietary RAW

| Capability | CinemaDNG | Proprietary RAW (BRAW / ProRes RAW / R3D) | **GPR / GVID (This Project)** |
| :--- | :--- | :--- | :--- |
| **Container** | Folder of 1,440 files/min | Single file | **Single crash-proof `.gvid` file** |
| **Power-Loss Recovery** | Fragile | Varies | **Per-frame CRCs + `END3` + prefix recovery** |
| **License / Royalties** | Open | Closed / royalty-bearing | **Dual Apache-2.0 / MIT (zero royalties)** |
| **Real-Time on Pi 5 (IMX477)** | Chokes storage/CPU | Unavailable | **24–50 fps `VC-5` / `AN02` / `AN01` / `BL01` (0 overruns)** |
| **Fidelity Modes** | Uncompressed / slow lossless | Fixed lossy | **4 explicit modes: `VC-5`, `AN02`, `AN01`, `BL01`** |
| **Look & Post Interop** | External sidecars | Vendor-locked | **Whole-reel virtual CinemaDNG `mount` (`--cfr-sync`) + macOS Finder launcher + ACES 2.0 AMF + Temporal-Denoised/CA-Corrected ProRes** |
| **Field Monitoring & CinePi** | External recorder | Proprietary | **Phone HUD (`1:1 ZOOM`, `5-ZONE` tilt/focus, shutter angle, `ETTR`, takes download) + native CinePi Redis / C++ `GvidRawSink`** |

### Four Explicit Operating Points (Same Container)
Measured on **Raspberry Pi 5** (`aarch64` Cortex-A76, live Sony IMX477 12-bit RAW + 4K12 replay):

| Codec (`--codec`) | What It Does | Live IMX477 `2028×1520` @ 24 fps | Live Pi 5 Max Verified Modes (0 Overruns) | Best For |
| :--- | :--- | ---: | :--- | :--- |
| **`vc5`** | Stock-compatible VC-5 wavelet | **14.7 MB/s (`1.59 bps`, 7.5×)** | `2028×1520` @ 40 fps, `2028×1080` @ 50 fps, 4K @ 61 fps | Maximum recording time, legacy GoPro GPR compat |
| **`an02`** | **Wavelet + Generalized Anscombe** (3-level 5/3 + Mäkitalo-Foi inverse) | **15.9 MB/s (`1.72 bps`, 7.0×)** | **`2028×1520` @ 24–35 fps, `2028×1080` @ 50 fps, 12.3 MP @ 10 fps** | **SD-card cinema RAW (~2.2× smaller than `AN01`, zero bias)** |
| **`an01`** | Photon-noise-optimal Generalized Anscombe (`0.5σ` MED+GR) | **35.7 MB/s (`3.86 bps`, 3.1–5.5×)** | `2028×1520` @ 40 fps, `2028×1080` @ 50 fps, 12.3 MP @ 10 fps | **Single-pixel `<1%` SNR penalty** cinema & 16-bit sensors |
| **`bl01`** | 4-thread MED + adaptive Golomb-Rice lossless | **56.9 MB/s (`6.16 bps`, 2.0–2.8×)** | `2028×1520` @ 40 fps, `2028×1080` @ 50 fps, 12.3 MP @ 10 fps | **100% bit-exact** archival plates, darks/flats, VFX |

---

## Quick Start (Build + One-Command Workflow)

```sh
cmake --preset raw-video-sdk
cmake --build --preset raw-video-sdk -j4
ctest --preset raw-video-sdk -j4 --output-on-failure
```

Use the unified **`tools/gpr_cam.py`** CLI for the full camera-to-Resolve workflow:

```sh
# 1. Record a single crash-proof RAW clip, launch the live HUD, or batch-ingest an existing CinemaDNG folder
python3 tools/gpr_cam.py record --codec an02 --output shot01.gvid --frames 120 --fps 24
python3 tools/gpr_cam.py live --out-dir /mnt/ssd/takes --port 8080 --codec an02
python3 tools/gpr_cam.py ingest ./CINEPI_DNG_FOLDER --output clip.gvid --codec an02 --step-sigma 0.75

# 2. Inspect integrity, codec, calibration, and embedded look
python3 tools/gpr_cam.py inspect shot01.gvid

# 3. Recover verified frames after a power cut / battery pull
python3 tools/gpr_cam.py recover cut_shot.gvid recovered.gvid

# 4. Mount a single clip OR an entire SSD/reel of .gvid (+ .wav) takes as zero-copy virtual CinemaDNG
#    (--cfr-sync pads any dropped sensor intervals via hardware pts_ns; or double-click tools/Mount_GVID_Takes.command on macOS)
python3 tools/gpr_cam.py mount /mnt/ssd/takes /tmp/CinemaDNG_Reel --cfr-sync
python3 tools/gpr_cam.py export shot01.gvid --out-dir ./shot01_dng --export-amf shot01.amf

# 5. Stream-render a calibrated ProRes 422 HQ + synced PCM audio master via C++ gpr_render_pipe
#    (Hamilton-Adams demosaic + highlight reconstruction + Filmic logarithmic shoulder or ARRI LogC3 (--transfer filmic|logc|rec709)
#     + DNG NoiseProfile 51041 5-frame Bayer temporal Wiener denoiser + OpcodeList3 lateral-CA + GainMap + 9-zone PSF deconvolution)
python3 tools/gpr_cam.py render shot01.gvid --output shot01_prores.mov --transfer filmic --demosaic ha --temporal-denoise 5f --psf imx477_16mm_profile.json --look look.json

# 6. Optional: full DNG 1.4 sensor + lens physical calibration (dark/defects, tilt-immune radial GainMap, Dual-Illuminant ColorChecker, lateral CA, 9-zone pinhole PSF/MTF50)
python3 tools/gpr_cam.py calibrate psf starfield_bl01.gvid --output psf.json
python3 tools/gpr_cam.py calibrate compile-profile --dark dark.json --flat-field flat.json --color color.json --geometry geom.json --psf psf.json --output imx477_16mm_profile.json
```

---

## Raspberry Pi HQ Camera (IMX477), CinePi & Apple Cinema Monitor
Ordered a **Raspberry Pi HQ Camera** or building a **CinePi** rig?
- **One-Command Pi 5 Installer & `.deb` Builder:** Run `./tools/install_pi_hq.sh` (or `./tools/install_pi_hq.sh --build-deb --cinepi-redis 127.0.0.1:6379`) on Raspberry Pi OS Bookworm to install `gpr_libcamera_app`, `gpr-cam`, and the boot-time `:8080` Cinema Monitor service.
- **Universal macOS + iPhone/iPad Cinema Monitor:** Open [`apps/GprCinemaMonitor/Package.swift`](apps/GprCinemaMonitor/Package.swift) in Xcode (or `swift run` on macOS) for a native SwiftUI cinema monitor over Wi-Fi, Ethernet, or USB-C tethering with Bonjour discovery, `1:1` RAW focus zoom, `5-ZONE` tilt meter, ARRI/SmallHD IRE False Color, Luma Waveform / RGB Histogram, and one-tap Takes download — or open `http://<pi-ip>:8080` in iPhone Safari and tap **Share → Add to Home Screen** for instant full-screen PWA monitoring.
- Follow the **[Pi HQ Camera Quickstart](docs/stock-pi-hq-quickstart.md)**, **[CinePi Integration Guide](docs/stock-cinepi-integration.md)** (`--cinepi-redis` GPIO/OLED bridge & `<gpr/gpr_cinepi_sink.hpp>` C++ sink), and the drop-in **[`contrib/cinepi-raw/`](contrib/cinepi-raw/README.md)** adapter.

---

## Documentation & Deeper Background
- **[Pi HQ Camera Quickstart](docs/stock-pi-hq-quickstart.md)** — libcamera capture on Raspberry Pi 5 (IMX477)
- **[Production Workflow & SDK Guide](docs/stock-production.md)** — full C/C++ capture API, recovery, and Pi 5 storage qualification
- **[Repository Guide](docs/stock-repository-guide.md)** — map of libraries, build profiles, tests, and research notes
- **[Vision](VISION.md)** & **[Release Verification](docs/stock-release-20261121.md)** — design principles and measured Pi 5 / M5 receipts

---

## SDK Foundation, Attribution & Background

Fast Bayer capture should leave the photographer room to choose the final image. This maintained fork combines stock-compatible VC-5 compression, GPR stills and checked GVID RAW video with explicit camera calibration and an optional desktop finishing path.

We are evolving the project independently while retaining its GoPro origins, contributor credits and dual Apache-2.0/MIT license. [Project direction](VISION.md) explains how optical knowledge, sensor noise, grain and optional AI fit together.

| Available foundation | What it provides |
|---|---|
| RAW codec | Optimized stock-compatible VC-5; four Bayer layouts and 12/14/16-bit word domains; explicit quality settings |
| GVID video | Bounded asynchronous capture, copied or leased inputs, timestamps, calibration, checksums, strict completion and explicit prefix recovery |
| Editable output | Calibrated GPR/DNG frames and an offline movie workflow for ordered camera stills, including 100 MP-class images |
| Rendering | Camera color/shading-aware SDK rendering, preserved lens-warp and baseline metadata, oriented JPEG exports, optional native preview and MOV transport |

The camera path requires no CNN, cloud service or model download. The stock VC-5 codec is lossy, including historical VC-5 companding. New reconstruction/grain proposals remain separate from verified release behavior.

### Minimal capture-only preset

```sh
cmake --preset raw-video
cmake --build --preset raw-video
ctest --preset raw-video
```

Start with the [production workflow guide](docs/stock-production.md) for SDK builds, a movie from 50 camera stills, editable exports, recovery and Pi 5 storage qualification. See [release evidence and limits](docs/stock-release-20261121.md) and [upstream review/attribution](docs/stock-upstream-review.md).

The SDK render port matches upstream PR #68 pixel for pixel in 48 bundled-sample comparisons on M5. That verifies the port, not an exact camera-JPEG match across cameras or firmware. Performance reporting uses **Raspberry Pi 5** as the embedded reference; M5 is a development and correctness host.

Sensor acquisition, target-camera storage/display scheduling, power and thermal qualification still need measurements on the actual camera. Encoder throughput, paced replay, durable recording rate and playback frame rate are different quantities. The release guide records them separately.

### Find your way around

The [repository guide](docs/stock-repository-guide.md) maps the production code, tools, tests and research. The [original GPR SDK introduction](docs/stock-original-sdk.md) covers the upstream format, command examples and wavelet codec background.
