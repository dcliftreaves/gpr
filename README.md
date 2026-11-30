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
| **Look & Post Interop** | External sidecars | Vendor-locked | **Embedded ACES 2.0 AMF + DNG / ProRes export** |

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
# 1. Record a single crash-proof RAW clip (from Pi HQ camera via libcamera, or RAW fixture)
python3 tools/gpr_cam.py record --codec an01 --output shot01.gvid --frames 120 --fps 24

# 2. Inspect integrity, codec, calibration, and embedded look
python3 tools/gpr_cam.py inspect shot01.gvid

# 3. Recover verified frames after a power cut / battery pull
python3 tools/gpr_cam.py recover cut_shot.gvid recovered.gvid

# 4. Export calibrated DNGs + ACES 2.0 AMF look sidecar (for DaVinci Resolve / Lightroom)
python3 tools/gpr_cam.py export shot01.gvid --out-dir ./shot01_dng --export-amf shot01.amf

# 5. Render a calibrated ProRes 422 HQ viewing master (neutral or with a gpr.look.v1 recipe)
python3 tools/gpr_cam.py render shot01.gvid --output shot01_prores.mov --look look.json
```

---

## Raspberry Pi HQ Camera (IMX477) Setup
Ordered a **Raspberry Pi HQ Camera**? Follow the step-by-step **[Pi HQ Camera Quickstart](docs/stock-pi-hq-quickstart.md)** to install `libcamera-dev`, build `gpr_libcamera_app`, and record your first real 24 fps single-file RAW video on Pi 5.

---

## Documentation & Deeper Background
- **[Pi HQ Camera Quickstart](docs/stock-pi-hq-quickstart.md)** — libcamera capture on Raspberry Pi 5 (IMX477)
- **[Production Workflow & SDK Guide](docs/stock-production.md)** — full C/C++ capture API, recovery, and Pi 5 storage qualification
- **[Previous SDK & Research Overview](docs/stock-sdk-overview.md)** — original fork overview, GoPro SDK lineage, and contributor credits
- **[Repository Guide](docs/stock-repository-guide.md)** — map of libraries, build profiles, tests, and research notes
- **[Vision](VISION.md)** & **[Release Verification](docs/stock-release-20261121.md)** — design principles and measured Pi 5 / M5 receipts
