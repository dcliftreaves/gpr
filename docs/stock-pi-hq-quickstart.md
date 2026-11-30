# Raspberry Pi HQ Camera (IMX477) Quickstart on Pi 5

This guide takes you from plugging in a **Raspberry Pi HQ Camera (Sony IMX477)** to recording your first crash-proof, single-file RAW video (`.gvid`) on a Raspberry Pi 5.

## 1. Verify Sensor Detection & Install `libcamera-dev`

After attaching the 22-pin FPC ribbon cable to CAM0 or CAM1 on Pi 5 and booting:

```sh
# Confirm the IMX477 sensor is enumerated
rpicam-hello --list-cameras

# Install libcamera development headers for gpr_libcamera_app
sudo apt-get update
sudo apt-get install -y libcamera-dev pkg-config cmake g++ zlib1g-dev
```

Typical IMX477 raw modes exposed by `libcamera`:
- **Full 12.3 MP:** `4056×3040` (`SBGGR12_CSI2P`, 12-bit packed)
- **2×2 Binned 2K / Cinema:** `2028×1520` (`SBGGR12_CSI2P`, 12-bit packed — up to 40–50 fps)
- **2×2 Binned 16:9:** `2028×1080` (`SBGGR12_CSI2P`, 12-bit packed)

## 2. Build the Capture Engine + `libcamera` Adapter

```sh
cmake -S . -B build-pi-cam -DCMAKE_BUILD_TYPE=Release \
  -DGPR_BUILD_SDK=OFF -DGPR_BUILD_STILL_APPS=OFF -DGPR_BUILD_LEGACY_CLI=OFF \
  -DGPR_ENABLE_VIDEO=ON -DGPR_BUILD_CAPTURE_APP=ON \
  -DGPR_BUILD_STOCK_VIDEO_EXPERIMENT=ON -DGPR_BUILD_LIBCAMERA_APP=ON
cmake --build build-pi-cam -j4
```

## 3. Record Your First Real Single-File RAW Clip

Use a fast USB-3 SSD (e.g., Samsung T5/T7 mounted at `/mnt/ssd`) for sustained 24 fps recording:

```sh
# Photon-noise-optimal AN01 (recommended: zero bias, ~5.5x smaller than raw)
./build-pi-cam/gpr_libcamera_app \
  --output /mnt/ssd/first_shot_an01.gvid \
  --codec an01 --width 2028 --height 1520 --fps 24 --frames 240 --queue 16

# Or bit-exact lossless BL01 (great for darks, flats, and calibration charts)
./build-pi-cam/gpr_libcamera_app \
  --output /mnt/ssd/dark_frame_bl01.gvid \
  --codec bl01 --width 4056 --height 3040 --fps 10 --frames 20 --queue 8
```

Or drive the full record → inspect → recover → export → render loop through **`tools/gpr_cam.py`**:

```sh
python3 tools/gpr_cam.py inspect /mnt/ssd/first_shot_an01.gvid
python3 tools/gpr_cam.py export /mnt/ssd/first_shot_an01.gvid --out-dir /mnt/ssd/first_shot_dng
```

## 4. First-Day Calibration Checklist (15 Minutes)
1. **Dark frames (`BL01`):** Lens cap on, record 20 frames at ISO 100 / 400 / 800 to measure `black_level` and `read_sigma` (`offset`).
2. **Flat frames (`BL01`):** Diffused uniform light at ~50% exposure to measure `gain_alpha` (photon shot-noise slope) and lens shading (`GainMap`).
3. **Power-loss test:** Start a 60 s recording, kill the process (`kill -9`) or pull power mid-shot, and run `python3 tools/gpr_cam.py recover broken.gvid recovered.gvid` to verify clean prefix recovery.
