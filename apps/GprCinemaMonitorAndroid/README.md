# GPR Cinema Monitor for Android (Kotlin + Jetpack Compose)

Native Android cinema monitor for Raspberry Pi 5 + HQ Camera (`gpr_libcamera_app`), skinned 1:1 with the Apple Universal Cinema Monitor and built-in `:8080` Web PWA.

## Features
- **Zero-Config Discovery:** Android `NsdManager` (`_gprcam._tcp`) + USB-C (`10.55.0.1:8080`) + `gpr-pi.local:8080` + last-working fallback (manual IP inside Settings).
- **Full-Bleed 24 fps Immersive Viewfinder:** Landscape OLED full-screen, keep-screen-on, 4dp red recording tally border, double-tap 1:1 RAW focus zoom.
- **Blackmagic Edge HUD:** Live `RES`, `FPS`, `SHUTTER` (cinema angles), `ISO` (1/3-stop), `WB` (Kelvin + Auto/Lock), `LENS` + `LENS CORRECTION: ON/OFF` + read-only `SENSOR` badge, `RAW` codec, Timecode, SSD telemetry.
- **6 Built-In Fuji/Cinema Film Packs:** `STD Filmic`, `2383 Print`, `CC Classic Chrome`, `ET Eterna`, `800T Night`, `BW Tri-X 400` with live preview, A/B bypass, and `.gvid` `gpr.look.v1` embedding.
- **1-Tap 12-Bit RAW `ETTR` Lock** + **Open Gate / Cinema Aspect Guides** (`2.39:1`, `1.85:1`, `16:9`, `4:3`, `9:16`, `OFF` + independent `3×3 THIRDS` & `CROSSHAIR`).
- **Zero-Cost Default `2D` Histogram** cycling `2D` → `HIST` (240-bin additive) → `WAVE` (3D phosphor) → `PARADE` (3D RGB Parade) → `VEC` (Vectorscope + skin-tone I-line).

## Build & Install on Your Android Phone
Open `apps/GprCinemaMonitorAndroid` in **Android Studio** and press **Run**, or build a debug APK from the command line:

```bash
cd apps/GprCinemaMonitorAndroid
./gradlew assembleDebug
adb install -r app/build/outputs/apk/debug/app-debug.apk
```
