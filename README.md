# GPR / GVID: Open-Source Single-File Cinema RAW & Pipeline for Raspberry Pi / CinePi

**Turn a $60 Raspberry Pi 5 + HQ / STARVIS 2 sensor into a real cinema camera — single-file crash-proof RAW (`2×–6.6×` smaller than CinemaDNG), silky filmic highlight roll-off, instant DaVinci Resolve workflows, and zero royalties (Apache-2.0 / MIT).**

---

## What We Are Trying to Achieve

1. **Priority 1 — An Open, Physics-First RAW Format & Pipeline (`.gvid` + `AN02`):**
   CinemaDNG dumps 1,440 separate files per minute (`161–260 MB/s` at 4K), choking SD cards and SSDs, while every modern single-file replacement (BRAW, ProRes RAW, R3D) is closed and proprietary. **GPR/GVID** stores an entire take in **one crash-proof, checksummed `.gvid` file** (recoverable after a battery pull) using **`AN02` Wavelet-Anscombe** — which calibrates quantization to the sensor's exact Poisson-Gaussian noise floor so you stop wasting disk bandwidth encoding random shot noise while keeping **100% of the real optical scene** (`±3.5 EV` and `±2500K` RAW grading latitude, zero DC bias).
2. **Priority 2 — Filmic, Cinema-Grade Footage Easily in Editing Tools:**
   Great open hardware shouldn't look like harsh digital video. Our C++ finishing pipeline (`gpr_render_pipe`) and zero-copy **Virtual CinemaDNG mounter** (`gpr_cam.py mount`) make Raspberry Pi / CinePi footage feel like an ARRI or RED camera in DaVinci Resolve:
   - **Channel-Selective Highlight Reconstruction** (eliminates magenta/pink clipped highlights while preserving sunlit foliage & sky hues),
   - **Soft-Knee Filmic Shoulder (`+6 stops` smooth roll-off)** or **ARRI LogC3 EI 800** (`--transfer filmic|logc|rec709`),
   - **Full DNG 1.4 Physical Calibration** (dark/defect healing, tilt-immune radial shading, dual-illuminant ColorChecker matrices, lateral CA `WarpRectilinear`, 5-frame DNG `NoiseProfile` Bayer temporal Wiener denoising, and spatially-varying 9-zone PSF deconvolution).
3. **Other Priorities — Cross-Platform 24 fps Cinema Monitoring (Apple, Android & Browser PWA):**
   Use the bright OLED/Retina screen you already own — **iPhone, iPad, Mac, Android phone, or any Windows/Linux browser** — as a Blackmagic-inspired 24 fps cinema monitor with zero-config discovery, 6 built-in Fuji/Cinema Film Packs (`gpr.look.v1` embedded non-destructively into `.gvid`), **1-tap 12-bit RAW `ETTR` lock**, `OPEN GATE` & cinema aspect guides (`2.39:1`, `1.85:1`, `16:9`, `4:3`, `9:16`) + Thirds/Crosshair, `1:1` RAW focus zoom, `5-ZONE` corner tilt balance, and **5 live scopes** (zero-cost `2D` default → `HIST` → 3D phosphor `WAVE` → 3D `PARADE` → `VEC`):
   - **Zero-Install Web PWA (Android, Windows, Linux, iOS):** Open `http://gpr-pi.local:8080` in Chrome/Edge/Safari and tap *Add to Home Screen*.
   - **Native Apple App (macOS, iOS, iPadOS):** [`apps/GprCinemaMonitor/`](apps/GprCinemaMonitor/README.md) (`GprCinemaMonitor.xcodeproj` + SwiftPM + `.cube` 3D LUT GPU engine).
   - **Native Android App (Kotlin + Jetpack Compose):** [`apps/GprCinemaMonitorAndroid/`](apps/GprCinemaMonitorAndroid/README.md) (`app-debug.apk` on GitHub Releases).

![GPR Cinema Monitor running live on iPhone](docs/assets/monitor_ios_landscape.png)

---

## Try It Right Now on Footage You Already Captured Today

Already have a folder of **CinePi / CinemaDNG `.dng` files** on your drive? Run these commands on **Windows, macOS, or Linux** to see how much smaller and cleaner your existing footage becomes — **without touching your camera first** (built-in zero-dependency C++ LJ92 decoder handles CinePi's compressed DNGs out of the box):

```sh
# 0. Build the SDK & CLI (Windows MSVC, macOS, or Linux / Raspberry Pi 5)
cmake --preset raw-video-sdk
cmake --build --preset raw-video-sdk --config Release -j4

# 1. Pack an existing CinemaDNG folder into ONE calibrated, crash-proof .gvid file
#    (Windows users can also drag-and-drop the folder onto tools/Ingest_CinemaDNG_to_GVID.bat)
python3 tools/gpr_cam.py ingest /path/to/CINEPI_CLIP_FOLDER \
  --output clip_an03.gvid --codec an03 --step-sigma 0.75

# 2. Render a calibrated Filmic (or ARRI LogC3) 10-bit master directly for DaVinci Resolve / Kdenlive
#    (Auto-uses Apple Silicon VideoToolbox ProRes on macOS; use --encoder dnxhr for Windows/Linux Resolve & Kdenlive,
#     or drag-and-drop any .gvid onto tools/Convert_GVID_to_Edit.bat on Windows!)
python3 tools/gpr_cam.py render clip_an03.gvid --output clip_filmic.mov
python3 tools/gpr_cam.py render clip_an03.gvid --output clip_dnxhr.mov  --encoder dnxhr
python3 tools/gpr_cam.py render clip_an03.gvid --output clip_logc.mov   --transfer logc

# 3. Or mount the .gvid instantly as zero-copy Virtual CinemaDNG (no disk extraction!)
#    macOS/Linux (built-in loopback NFSv3):
python3 tools/gpr_cam.py mount clip_an03.gvid /tmp/Resolve_Reel --cfr-sync
#    Windows (built-in WebDAV loopback or WinFsp native drive, OR drag-and-drop onto tools/Mount_GVID_Virtual_CinemaDNG.bat):
python tools/gpr_cam.py mount clip_an03.gvid Z: --backend auto --cfr-sync
```

### Measured Results on Official CinePi 4K Footage (`3872×2180`, 24 fps)

| Source Clip & Mode | Files | Data Rate @ 24 fps | Size Reduction vs Original DNG | Raw Bayer PSNR | Post-Grade Latitude |
| :--- | :---: | :---: | :---: | :---: | :--- |
| **CinePi 16-bit 4K (`C00001`, original)** | 1,440 / min | `260.7 MB/s` | `1.00×` | `∞` | Reference |
| **`AN02 0.50σ` (Archival `.gvid`)** | **1 `.gvid`** | **`53.7 MB/s`** | **`4.85×` smaller** | **`56.66 dB`** | **`±3.5 EV` + `2000K` WB (`<0.23` tint drift)** |
| **`AN02 0.75σ` (Balanced `.gvid`)** | **1 `.gvid`** | **`39.3 MB/s`** | **`6.64×` smaller** | **`54.34 dB`** | **Visually identical at 1:1 4K, zero banding** |
| **`AN02 1.00σ` (Compact `.gvid`)** | **1 `.gvid`** | **`31.7 MB/s`** | **`8.23×` smaller** | **`52.93 dB`** | **`±2.0 EV` SD-card safe 4K** |
| **CinePi 12-bit LJ92 4K (`C00048`, original)** | 1,440 / min | `161.1 MB/s` | `1.00×` | `∞` | Reference (4 wrap px/frame) |
| **`AN02 1.00σ` calibrated (`.gvid`)** | **1 `.gvid`** | **`75.0 MB/s`** | **`2.15×` smaller (`4.05×` vs uncomp.)** | **`60.64 dB`** | **`+3.5 dB` cleaner & `9×` less bias than VC-5 Q4** |

---

## Live Raspberry Pi 5 Capture & Four Explicit Operating Points

Measured live on **Raspberry Pi 5** (`aarch64` Cortex-A76, Sony IMX477 12-bit RAW, **0 overruns**):

| Codec (`--codec`) | What It Does | Live IMX477 `2028×1520` @ 24 fps | Live Pi 5 Max Verified Modes (0 Overruns) | Best For |
| :--- | :--- | ---: | :--- | :--- |
| **`an02`** *(recommended)* | **Wavelet + Generalized Anscombe** (3-level 5/3 + Mäkitalo-Foi inverse) | **15.9 MB/s (`1.72 bps`, 7.0×)** | **`2028×1520` @ 24–35 fps, `2028×1080` @ 50 fps, 12.3 MP @ 10 fps** | **SD-card cinema RAW (`~2.2×` smaller than `AN01`, zero bias)** |
| **`vc5`** | Stock-compatible VC-5 wavelet | **14.7 MB/s (`1.59 bps`, 7.5×)** | `2028×1520` @ 40 fps, `2028×1080` @ 50 fps, 4K @ 61 fps | Maximum recording time, legacy GoPro GPR compat |
| **`an01`** | Photon-noise-optimal Generalized Anscombe (`0.5σ` MED+GR) | **35.7 MB/s (`3.86 bps`, 3.1–5.5×)** | `2028×1520` @ 40 fps, `2028×1080` @ 50 fps, 12.3 MP @ 10 fps | Single-pixel `<1%` SNR penalty cinema & 16-bit sensors |
| **`bl01`** | 4-thread MED + adaptive Golomb-Rice lossless | **56.9 MB/s (`6.16 bps`, 2.0–2.8×)** | `2028×1520` @ 40 fps, `2028×1080` @ 50 fps, 12.3 MP @ 10 fps | 100% bit-exact archival plates, darks/flats, VFX |

### Full Camera-to-Resolve CLI (`tools/gpr_cam.py`)

```sh
# 1. Record live on Pi 5, launch the :8080 Cinema Monitor HUD, or ingest existing CinemaDNG folders
python3 tools/gpr_cam.py record --codec an02 --output shot01.gvid --frames 120 --fps 24
python3 tools/gpr_cam.py live --out-dir /mnt/ssd/takes --port 8080 --codec an02
python3 tools/gpr_cam.py ingest ./CINEPI_DNG_FOLDER --output clip.gvid --codec an02 --step-sigma 0.75

# 2. Inspect integrity, codec, calibration, and embedded ACES 2.0 AMF look
python3 tools/gpr_cam.py inspect shot01.gvid

# 3. Recover verified frames after a power cut / battery pull
python3 tools/gpr_cam.py recover cut_shot.gvid recovered.gvid

# 4. Mount a single clip OR an entire SSD/reel of .gvid (+ .wav) takes as zero-copy virtual CinemaDNG
#    (--cfr-sync pads dropped sensor intervals via hardware pts_ns; or double-click tools/Mount_GVID_Takes.command on macOS)
python3 tools/gpr_cam.py mount /mnt/ssd/takes /tmp/CinemaDNG_Reel --cfr-sync
python3 tools/gpr_cam.py export shot01.gvid --out-dir ./shot01_dng --export-amf shot01.amf

# 5. Stream-render a calibrated ProRes 422 HQ + synced PCM audio master via C++ gpr_render_pipe
#    (Hamilton-Adams demosaic + channel-selective highlight reconstruction + Filmic soft-knee or ARRI LogC3
#     + DNG NoiseProfile 51041 5-frame Bayer temporal Wiener denoiser + lateral-CA + GainMap + 9-zone PSF deconvolution)
python3 tools/gpr_cam.py render shot01.gvid --output shot01_prores.mov --transfer filmic --demosaic ha --temporal-denoise 5f --psf imx477_16mm_profile.json

# 6. Optional: full DNG 1.4 sensor + lens physical calibration (dark/defects, radial GainMap, ColorChecker, lateral CA, 9-zone PSF/MTF50)
python3 tools/gpr_cam.py calibrate psf starfield_bl01.gvid --output psf.json
python3 tools/gpr_cam.py calibrate compile-profile --dark dark.json --flat-field flat.json --color color.json --geometry geom.json --psf psf.json --output imx477_16mm_profile.json
```

---

## Raspberry Pi HQ Camera (IMX477), CinePi & Apple Cinema Monitor
- **One-Command Pi 5 Installer & `.deb` Builder:** Run `./tools/install_pi_hq.sh` (or `./tools/install_pi_hq.sh --build-deb --cinepi-redis 127.0.0.1:6379`) on Raspberry Pi OS Bookworm to install `gpr_libcamera_app`, `gpr-cam`, and the boot-time `:8080` Cinema Monitor service.
- **Universal macOS + iPhone/iPad Cinema Monitor:** Open [`apps/GprCinemaMonitor/Package.swift`](apps/GprCinemaMonitor/Package.swift) in Xcode (or `cd apps/GprCinemaMonitor && swift run` on macOS) for a native SwiftUI cinema monitor over Wi-Fi, Ethernet, or USB-C tethering — or open `http://<pi-ip>:8080` in iPhone Safari and tap **Share → Add to Home Screen** for instant full-screen PWA monitoring.
- **CinePi Drop-In Integration:** Follow the **[Pi HQ Camera Quickstart](docs/stock-pi-hq-quickstart.md)**, **[CinePi Integration Guide](docs/stock-cinepi-integration.md)** (`--cinepi-redis` GPIO/OLED bridge & `<gpr/gpr_cinepi_sink.hpp>` C++ sink), and the upstream-ready **[`contrib/cinepi-raw/`](contrib/cinepi-raw/README.md)** adapter.

---

## Documentation & SDK Foundation
- **[Pi HQ Camera Quickstart](docs/stock-pi-hq-quickstart.md)** — libcamera capture on Raspberry Pi 5 (IMX477)
- **[Production Workflow & SDK Guide](docs/stock-production.md)** — full C/C++ capture API, recovery, and Pi 5 storage qualification
- **[Repository Guide](docs/stock-repository-guide.md)** — map of libraries, build profiles, tests, and research notes
- **[Vision](VISION.md)** & **[Release Verification](docs/stock-release-20261121.md)** — design principles and measured Pi 5 / M5 receipts
- **[Original GPR SDK Introduction](docs/stock-original-sdk.md)** & **[Upstream Review](docs/stock-upstream-review.md)** — GoPro origins, contributor credits, and dual Apache-2.0/MIT license

### Minimal capture-only preset
```sh
cmake --preset raw-video
cmake --build --preset raw-video
ctest --preset raw-video
```
