# GPR Cinema Monitor (macOS, iOS & iPadOS)

Universal Blackmagic-inspired cinema monitor for Raspberry Pi 5 + HQ Camera (`gpr_libcamera_app`).

## Highlights
- **Zero-config discovery:** Auto-connects over USB-C gadget (`10.55.0.1`), Bonjour (`_gprcam._tcp`), or `gpr-pi.local` (manual IP lives inside Settings).
- **Full-bleed Cinema HUD:** Live FPS, Shutter Angle (`180°`), 1/3-stop ISO, Kelvin WB, Lens Annotation + `Lens Correction: ON/OFF`, Open Gate & cinema aspect guides (`2.39:1`, `1.85:1`, `16:9`, `4:3`, `9:16`) with independent Thirds & Crosshair.
- **1-Tap RAW `ETTR` Lock:** Meters the true 12-bit RAW highlight ceiling on the Pi and locks manual exposure right below clipping with `180°` shutter priority.
- **Zero-Cost Default Scope + Real-Time Volumetric Scopes:** Defaults to a zero-CPU `2D` Histogram, cycling `2D` → `HIST` (240-bin additive) → `WAVE` (3D phosphor) → `PARADE` (3D RGB Parade) → `VEC` (Vectorscope).
- **GPU Film Packs & `.cube` 3D LUTs:** 6 built-in Fuji/cinema looks (`STD Filmic`, `2383 Print`, `CC Classic Chrome`, `ET Eterna`, `800T Night`, `BW Tri-X`) + custom `.cube` import, non-destructively embedded into `.gvid` headers (`gpr.look.v1`).

## Run on macOS
```bash
cd apps/GprCinemaMonitor
swift run -c release GprCinemaMonitor
```

## Deploy to iPhone / iPad (OLED Pocket Cinema Monitor)
1. Open `apps/GprCinemaMonitor/GprCinemaMonitor.xcodeproj` in Xcode.
2. Select the **`GprCinemaMonitor`** target → **Signing & Capabilities** → pick your Apple ID / Personal Team.
3. Plug in your iPhone or iPad, select it as the run destination, and press **⌘R**.

`AppSupport/Info.plist` already includes `NSLocalNetworkUsageDescription`, `_gprcam._tcp` Bonjour discovery, `NSAllowsLocalNetworking`, and full-screen landscape cinema layout.
