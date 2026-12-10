# Raspberry Pi HQ Camera (IMX477) Quickstart on Pi 5

This guide takes you from plugging a **Raspberry Pi HQ Camera (Sony IMX477)** into a **Raspberry Pi 5** to recording, recovering, exporting DNGs, and rendering ProRes 422 HQ from single-file crash-proof RAW video (`.gvid`).

## 1. Verify Sensor Detection & Install Dependencies

After attaching the 22-pin FPC ribbon cable to `CAM0` or `CAM1` on Pi 5 and booting:

```sh
# Confirm the IMX477 sensor is enumerated by rpi/pisp
rpicam-hello --list-cameras

# Install libcamera development headers and Python/FFmpeg render dependencies
sudo apt-get update
sudo apt-get install -y libcamera-dev pkg-config cmake g++ zlib1g-dev \
  ffmpeg python3-numpy python3-tifffile
```

### Verified Sony IMX477 Modes on Pi 5 (`rpi/pisp`)
On Pi 5, RP1's CFE delivers uncompressed Bayer frames as 16-bit `BYR2` (`SBGGR16`, 12 sensor bits in `[15:4]` with 4 zero LSBs). `gpr_libcamera_app` automatically negotiates `SBGGR16`, runs an auxiliary `640×480` ISP `Viewfinder` stream so PiSP's IPA executes live AE/AGC and AWB, unpacks the exact native **12-bit (`0..4095`) `BGGR`** samples, and embeds per-frame calibrated DNG metadata (`BlackLevel=256`, `WhiteLevel=4095`, Sony IMX477 `ColorMatrix1`, live AWB `AsShotNeutral`, gain-adaptive `NoiseProfile` tag `51041`, and PiSP's `luminance_lut` lens-shading `OpcodeList2` `GainMap` tag `51009`) so no external sidecar file is needed:

| Mode | Resolution | Native Depth / CFA | Max FPS | Recommended Use |
| :--- | :--- | :--- | :--- | :--- |
| **2×2 Binned Cinema** | `2028×1520` (4:3) | 12-bit `BGGR` | 24–40 fps | Primary 24 fps RAW cinema mode (`an02`, `an01`, `bl01`, `vc5`) |
| **2×2 Binned 16:9** | `2028×1080` (16:9) | 12-bit `BGGR` | 24–50 fps | Widescreen 24/30/50 fps RAW video (`an02` hits 50 fps @ 23.7 MB/s!) |
| **Full 12.3 MP Sensor** | `4056×3040` (4:3) | 12-bit `BGGR` | 10 fps | Full-sensor 4K+ RAW timelapse, bursts, and calibration stills |

## 2. Build the Capture Engine + `libcamera` Adapter

```sh
cmake -S . -B build-pi-cam -DCMAKE_BUILD_TYPE=Release \
  -DGPR_BUILD_SDK=OFF -DGPR_BUILD_STILL_APPS=OFF -DGPR_BUILD_LEGACY_CLI=OFF \
  -DGPR_ENABLE_VIDEO=ON -DGPR_BUILD_CAPTURE_APP=ON \
  -DGPR_BUILD_STOCK_VIDEO_EXPERIMENT=ON -DGPR_BUILD_LIBCAMERA_APP=ON
cmake --build build-pi-cam -j4
```

## 3. Record, Inspect, Recover, Export & Render with `tools/gpr_cam.py`

Use an SSD (e.g. USB-3 or NVMe at `/mnt/ssd`) for sustained `BL01`/`AN01` capture (`VC-5` Q3 writes ~15 MB/s and even fits on fast SD cards):

```sh
# 1. Launch the live phone/browser Cinema Monitor HUD (http://<pi-ip>:8080/)
#    Includes focus peaking, peak-hold focus meter, highlight zebras, RGB histogram,
#    live 180-deg shutter / ISO / AWB lock / codec selector (AN02, AN01, BL01, VC-5), and REC / STOP:
python3 tools/gpr_cam.py live --out-dir /mnt/ssd/takes --port 8080 --codec an02

# Or record a headless clip directly (with optional synced ALSA WAV audio sidecar):
python3 tools/gpr_cam.py record \
  --output /mnt/ssd/shot_an02.gvid \
  --codec an02 --width 2028 --height 1520 --fps 24 --frames 120 --queue 12

# Optional: lock manual 180-degree shutter (1/48 s = 20833 us) & ISO gain, or embed a look
python3 tools/gpr_cam.py record \
  --output /mnt/ssd/shot_vc5.gvid \
  --codec vc5 --quality 3 --width 2028 --height 1520 --fps 24 --frames 120 \
  --shutter-us 20833 --gain 2.0 --look my_look.json

# 2. Inspect clip integrity (END3 trailer, frame count, embedded look)
python3 tools/gpr_cam.py inspect /mnt/ssd/shot_an02.gvid

# 3. Recover all verified complete frames if power was cut mid-shot
python3 tools/gpr_cam.py recover /mnt/ssd/powercut.gvid /mnt/ssd/recovered.gvid

# 4. Mount instantly (~120 ms, zero disk extraction, zero macFUSE) as a virtual CinemaDNG folder
python3 tools/gpr_cam.py mount /mnt/ssd/shot_an02.gvid /tmp/shot_cinemadng
# Or unpack standalone DNG files to disk:
python3 tools/gpr_cam.py export /mnt/ssd/shot_an02.gvid --out-dir /mnt/ssd/shot_dng

# 5. Stream-render a calibrated Rec.709 ProRes 422 HQ .mov via C++ gpr_render_pipe
#    (Hamilton-Adams edge-directed demosaic + Bayer hot/dead pixel healing + DNG GainMap shading;
#     ~36–56 fps on Apple Silicon Mac, ~3.1–4.3 fps on Pi 5, zero temporary TIFF writes)
python3 tools/gpr_cam.py render /mnt/ssd/shot_an02.gvid --output /mnt/ssd/shot_prores.mov --demosaic ha

# 6. Optional: calibrate a custom sensor's PTC noise curve or per-lens flat-field DNG GainMap
python3 tools/gpr_cam.py calibrate imx477-profile
python3 tools/gpr_cam.py calibrate flat-field /mnt/ssd/flat_bl01.gvid --output lens_gainmap.json
```

### Measured Live Pi 5 + IMX477 Throughput (0 Overruns Across Verified Modes)

| Mode & Codec | Resolution @ FPS | Overruns | Data Rate | Compression vs 12-bit RAW |
| :--- | :--- | :--- | :--- | :--- |
| **`VC-5` Q3** (fast wavelet) | `2028×1520` @ 24 fps | **0** | **14.7 MB/s** (`1.59 bps`) | **7.5×** |
| **`AN02`** (Wavelet + Anscombe) | `2028×1520` @ 24 fps | **0** | **15.9 MB/s** (`1.72 bps` @ gain 16×) | **7.0×** (**2.24× smaller than `AN01`**, zero bias, SD-card safe!) |
| **`AN02` 50 fps High-Speed** | `2028×1080` @ 50 fps | **0** | **23.7 MB/s** (`1.73 bps` @ gain 16×) | **6.9×** (max 1080p sensor rate!) |
| **`AN02` Full 12.3 MP** | `4056×3040` @ 10 fps | **0** | **27.3 MB/s** (`1.77 bps` @ gain 16×) | **6.8×** (**2.25× smaller than `AN01`**, fits on SD card!) |
| **`AN01`** (gain-adaptive `0.5σ`) | `2028×1520` @ 24 fps | **0** | **35.7 MB/s** (`3.86 bps` @ gain 16×) | **3.1× – 5.5×** (zero bias + DNG `NoiseProfile`) |
| **`BL01`** (bit-exact lossless) | `2028×1520` @ 24 fps | **0** | **56.9 MB/s** (`6.16 bps` @ gain 16×) | **1.95× – 2.1×** (bit-exact) |
| **`AN01` Full 12.3 MP** | `4056×3040` @ 10 fps | **0** | **61.5 MB/s** (`3.99 bps` @ gain 13.7×) | **3.0× – 5.5×** |
| **`BL01` Full 12.3 MP** | `4056×3040` @ 10 fps | **0** | **127.7 MB/s** (`8.29 bps` @ gain 16×) | **1.45× – 2.1×** (bit-exact) |

## 4. First-Day Calibration Checklist (15 Minutes)
1. **Dark frames (`BL01`):** Put the lens cap on and record 20 frames at `--gain 1.0`, `4.0`, and `8.0` to characterize `black_level` (`256` ADU) and read noise `read_sigma`.
2. **Flat frames (`BL01`):** Shoot diffused uniform light at ~50% exposure to verify photon shot-noise slope (`gain_alpha`) and lens shading (`GainMap`).
3. **Power-loss test:** Start a recording, kill `-9` or pull power mid-shot, and run `python3 tools/gpr_cam.py recover` to verify deterministic prefix recovery.
