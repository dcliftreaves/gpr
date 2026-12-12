# CinePi Integration Guide: Single-File `.gvid` RAW (`AN02` / `AN01` / `BL01` / `VC-5`)

CinePi rigs built around the **Raspberry Pi 5 + Sony IMX477 HQ Camera** traditionally write uncompressed 12-bit CinemaDNG sequences (`1,440` separate `.dng` files per minute at 24 fps, `~110 MB/s`), requiring external USB-3 SSDs and frequently dropping frames when filesystem metadata stalls.

**GPR/GVID** gives CinePi builders two drop-in paths to record crash-proof **single-file `.gvid` RAW video** (`15.9 MB/s` in `AN02` Wavelet-Anscombe mode — small enough for internal microSD cards, with `0` overruns up to `2028×1080` @ 50 fps and `4056×3040` 12.3 MP @ 10 fps) and mount entire reels in DaVinci Resolve in `< 0.2 s` with zero disk extraction.

---

## Path A: Zero-Patch Hardware Integration (`--cinepi-redis`)

If your rig already runs **`cinepi-controller`** (driving physical GPIO REC buttons, rotary ISO / shutter-angle encoders, tally LEDs, and an I2C SSD1306/SH1106 OLED screen via local Redis on `127.0.0.1:6379`), you do **not** need to patch or recompile `cinepi-raw` at all.

`gpr_libcamera_app` includes a native, zero-dependency POSIX TCP Redis RESP bridge (`--cinepi-redis`):

```sh
python3 tools/gpr_cam.py live \
  --out-dir /mnt/ssd/takes \
  --port 8080 \
  --codec an02 \
  --cinepi-redis 127.0.0.1:6379
```

### Supported CinePi Redis Keys (`127.0.0.1:6379`)

| Direction | Redis Key | Values | Behavior |
| :--- | :--- | :--- | :--- |
| **Controller → Camera** | `rec` | `"1"` / `"0"` | Starts / finalizes a crash-proof `.gvid` take (synced bidirectionally with the `:8080` phone HUD) |
| **Controller → Camera** | `iso` | `"100"` .. `"3200"` (`"0"` = Auto) | Updates sensor `AnalogueGain` (`iso / 100.0`) live |
| **Controller → Camera** | `shutter_a` | `"45"` .. `"360"` (`"0"` = Auto) | Updates cinema shutter angle in degrees (e.g. `180` → `1/48 s` at 24 fps) |
| **Controller → Camera** | `gvid_codec` | `"an02"`, `"an01"`, `"bl01"`, `"vc5"` | Switches active RAW codec while in standby |
| **Camera → OLED / Tally** | `is_recording`, `is_writing_buf` | `"1"` / `"0"` | Drives CinePi GPIO tally LED and OLED REC indicator |
| **Camera → OLED** | `frames`, `overruns` | Integer string | Live recorded frame count & buffer overrun counter |
| **Camera → OLED** | `space_left`, `color_temp` | Float GB / Kelvin | Remaining SSD/SD space in GiB and live AWB Kelvin |
| **Camera → OLED** | `focus_score`, `focus_balance` | Float | Center Tenengrad sharpness and 4-corner tilt-alignment ratio (`0.0..1.0`) |

---

## Path B: Embedding `<gpr/gpr_cinepi_sink.hpp>` Inside `cinepi-raw` (`rpicam-apps`)

If you maintain a custom C++ fork of `cinepi-raw` / `rpicam-apps` and want to replace its multi-threaded `dng_save()` encoder with single-file `.gvid`:

1. Install or package the minimal `capture` profile (`zero` Adobe DNG SDK dependency, `< 300 KB` static library):
   ```sh
   ./tools/install_pi_hq.sh --prefix /usr/local
   ```
2. In your `cinepi-raw` `CMakeLists.txt`:
   ```cmake
   find_package(GPR REQUIRED COMPONENTS capture)
   target_link_libraries(cinepi-raw PRIVATE GPR::capture)
   ```
3. In your RAW frame output stage, include `<gpr/gpr_cinepi_sink.hpp>` and replace `dng_save()` with `gpr::cinepi::GvidRawSink`:
   ```cpp
   #include <gpr/gpr_cinepi_sink.hpp>

   gpr::cinepi::GvidRawSink gvid_sink;
   gvid_sink.open("/media/RAW/take_001.gvid",
                  2028, 1520, "BGGR",
                  /*fps_num=*/24, /*fps_den=*/1,
                  /*codec=*/"an02");

   // Inside your libcamera requestCompleted callback (RP1 16-bit SBGGR16 BYR2 buffer):
   gpr::cinepi::FrameTelemetry tel{};
   tel.timestamp_ns = sensor_timestamp_ns;
   tel.exposure_us = exposure_us;
   tel.analogue_gain = analogue_gain;
   tel.colour_temperature_k = colour_temp_k;
   gvid_sink.submit_pisp_byr2_16_as_12(mapped_raw_ptr, raw_stride_bytes, tel);

   // On stop recording (flushes encoder queue and writes CRC-checked END3 trailer):
   gvid_sink.close();
   ```

---

## Post-Production: Faster Than CinemaDNG

Instead of copying tens of thousands of `.dng` files off the SSD:
- **macOS Finder:** Double-click `tools/Mount_GVID_Takes.command` and select your SSD/SD `takes/` folder. Every `.gvid` (+ `.wav`) take mounts in `< 0.2 s` as its own virtual CinemaDNG folder ready to drag straight into DaVinci Resolve's Media Pool (with automatic `--cfr-sync` hardware `pts_ns` hold-frame protection).
- **Direct ProRes 422 HQ + Audio Daily (with Physics-Guided Temporal Denoising & Lateral CA Correction):**
  ```sh
  python3 tools/gpr_cam.py render /mnt/ssd/takes/take_001.gvid \
    --output take_001_prores.mov \
    --temporal-denoise 5f
  ```
