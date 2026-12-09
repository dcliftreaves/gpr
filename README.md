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
| **Real-Time on Pi 5 (4K)** | Chokes storage/CPU | Unavailable | **24 fps `VC-5`, 24.4 fps `AN01`, 21.4 fps `BL01`** |
| **Fidelity Modes** | Uncompressed / slow lossless | Fixed lossy | **3 explicit modes: `VC-5`, `AN01`, `BL01`** |
| **Look & Post Interop** | External sidecars | Vendor-locked | **Zero-copy virtual CinemaDNG `mount` + ACES 2.0 AMF + `55 fps` ProRes** |
| **Field Monitoring** | External recorder | Proprietary | **Built-in phone/browser HUD (`live`): focus peaking, zebras, histogram, REC** |

### Three Explicit Operating Points (Same Container)
All measured on **Raspberry Pi 5** (`aarch64` Cortex-A76, real 4K 12-bit Bayer `3840×2160`):

| Codec (`--codec`) | What It Does | Pi 5 4K12 Rate | Pi 5 4K12 Speed (Encode / Decode) | Best For |
| :--- | :--- | ---: | ---: | :--- |
| **`vc5`** | Stock-compatible VC-5 wavelet | ~0.5–2.3 bps | **61 fps** (16.3 ms) / real-time | Maximum recording time, legacy GoPro GPR compat |
| **`an01`** | Photon-noise-optimal Generalized Anscombe (`0.5σ`) | **2.90 bps (5.5×)** | **24.4 fps** (41.0 ms) / **30.8 fps** | **Zero-bias, <1% SNR penalty** cinema & 16-bit sensors |
| **`bl01`** | 4-thread MED + adaptive Golomb-Rice lossless | **5.72 bps (2.8×)** | **21.4 fps** (46.6 ms) / **29.5 fps** | **100% bit-exact** archival plates, darks/flats, VFX |

---

## Quick Start (Build + One-Command Workflow)

```sh
cmake --preset raw-video-sdk
cmake --build --preset raw-video-sdk -j4
ctest --preset raw-video-sdk -j4 --output-on-failure
```

Use the unified **`tools/gpr_cam.py`** CLI for the full camera-to-Resolve workflow:

```sh
# 1. Record a single crash-proof RAW clip (or launch the live phone/browser HUD with focus peaking!)
python3 tools/gpr_cam.py record --codec an01 --output shot01.gvid --frames 120 --fps 24
python3 tools/gpr_cam.py live --out-dir /mnt/ssd/takes --port 8080

# 2. Inspect integrity, codec, calibration, and embedded look
python3 tools/gpr_cam.py inspect shot01.gvid

# 3. Recover verified frames after a power cut / battery pull
python3 tools/gpr_cam.py recover cut_shot.gvid recovered.gvid

# 4. Mount as an instant zero-copy virtual CinemaDNG folder for DaVinci Resolve (or export DNG files)
python3 tools/gpr_cam.py mount shot01.gvid /tmp/shot01_cinemadng
python3 tools/gpr_cam.py export shot01.gvid --out-dir ./shot01_dng --export-amf shot01.amf

# 5. Stream-render a calibrated ProRes 422 HQ master via C++ gpr_render_pipe (~56 fps on Mac, zero temp TIFFs)
python3 tools/gpr_cam.py render shot01.gvid --output shot01_prores.mov --look look.json
```

---

## Raspberry Pi HQ Camera (IMX477) Setup
Ordered a **Raspberry Pi HQ Camera**? Follow the step-by-step **[Pi HQ Camera Quickstart](docs/stock-pi-hq-quickstart.md)** to install `libcamera-dev`, build `gpr_libcamera_app`, and record your first real 24 fps single-file RAW video on Pi 5.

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
