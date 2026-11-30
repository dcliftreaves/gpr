# GPR: editable RAW, camera knowledge and reproducible looks

Fast Bayer capture should leave the photographer room to choose the final image. This maintained fork combines stock-compatible VC-5 compression, GPR stills and checked GVID RAW video with explicit camera calibration and an optional desktop finishing path.

We are evolving the project independently while retaining its GoPro origins, contributor credits and dual Apache-2.0/MIT license. [Project direction](VISION.md) explains how optical knowledge, sensor noise, grain and optional AI fit together.

| Available foundation | What it provides |
|---|---|
| RAW codec | Optimized stock-compatible VC-5; four Bayer layouts and 12/14/16-bit word domains; explicit quality settings |
| GVID video | Bounded asynchronous capture, copied or leased inputs, timestamps, calibration, checksums, strict completion and explicit prefix recovery |
| Editable output | Calibrated GPR/DNG frames and an offline movie workflow for ordered camera stills, including 100 MP-class images |
| Rendering | Camera color/shading-aware SDK rendering, preserved lens-warp and baseline metadata, oriented JPEG exports, optional native preview and MOV transport |

The camera path requires no CNN, cloud service or model download. The codec is lossy, including historical VC-5 companding. New reconstruction/grain proposals remain separate from verified release behavior.

## Build and try

```sh
cmake --preset raw-video
cmake --build --preset raw-video
ctest --preset raw-video
```

Start with the [production workflow guide](docs/stock-production.md) for SDK builds, a movie from 50 camera stills, editable exports, recovery and Pi 5 storage qualification. See [release evidence and limits](docs/stock-release-20261121.md) and [upstream review/attribution](docs/stock-upstream-review.md).

The SDK render port matches upstream PR #68 pixel for pixel in 48 bundled-sample comparisons on M5. That verifies the port, not an exact camera-JPEG match across cameras or firmware. Performance reporting uses **Raspberry Pi 5** as the embedded reference; M5 is a development and correctness host.

Sensor acquisition, target-camera storage/display scheduling, power and thermal qualification still need measurements on the actual camera. Encoder throughput, paced replay, durable recording rate and playback frame rate are different quantities. The release guide records them separately.

## Find your way around

The [repository guide](docs/stock-repository-guide.md) maps the production code, tools, tests and research. The [original GPR SDK introduction](docs/stock-original-sdk.md) covers the upstream format, command examples and wavelet codec background.
