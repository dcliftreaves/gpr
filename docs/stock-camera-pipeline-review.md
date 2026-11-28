# Camera integration and rendering references

## What Apple exposes

- [ProRAW stills](https://developer.apple.com/videos/play/wwdc2021/10160/) and [AVFoundation capture](https://developer.apple.com/documentation/avfoundation/capturing-photos-in-raw-and-apple-proraw-formats) distinguish Bayer RAW from a scene-referred RGB DNG that can contain fused, demosaiced exposures. Apple describes a 12-bit adaptively companded representation with lossless compression of the stored codes. Linearization tells the reader how to interpret the codes. Baseline exposure and sharpness, ProfileGainTableMap and ProfileToneCurve guide the default rendering. Semantic masks can accompany the image. A DNG profile gain table for tone rendering has a different purpose from a lens shading GainMap opcode.
- [Photographic Styles](https://support.apple.com/en-gb/guide/iphone/iph629d2cd37/26/ios/26) provides capture-time preview and subsequent editing for supported High Efficiency photos. This is a reference for the user workflow. Apple documents the editable controls, while its full rendering implementation is private.
- [ProRes RAW](https://www.apple.com/final-cut-pro/docs/Apple_ProRes_RAW.pdf) preserves the mosaic through codec decoding, then runs RAW processing. Apple documents camera-maker processing plug-ins and [iPhone support in Final Cut Camera](https://www.apple.com/newsroom/2025/09/apple-announces-final-cut-camera-2-0/). This is the closer precedent for GVID.

## Commercial options and what to reuse

| Need | Existing options | How they fit |
|---|---|---|
| Sensor and ISP tuning | [DXOMARK](https://corp.dxomark.com/catalog/services/testing-benchmarking/tuning-services/), [MM Solutions](https://www.mm-sol.com/image-quality-tuning/) | Services for module characterization, platform tuning and verification. Evaluate against the target sensor, ISP and expected calibration deliverables. |
| Computational imaging | [Visidon](https://www.visidon.fi/solutions/), [MM Solutions](https://www.mm-sol.com/camera-algorithms/) | Vendors offer optical correction, HDR and multi-frame noise reduction for embedded platforms. Evaluate only for a defined capture or render gap. |
| Lab measurement | [Imatest](https://www.imatest.com/services/test-lab/) | Fixtures, objective analysis and testing services. A candidate for outside validation when internal measurements become the limiting factor. |
| Camera-side Bayer compression | [intoPIX TicoRAW / JPEG XS RAW](https://www.intopix.com/tico-raw) | ARM64 SDK and hardware IP options. A commercial comparison for GVID. Ask for decoded sample accuracy, latency and bandwidth on the same inputs and target before comparing claims. |
| Bit-exact archival coding | [ARRI/CODEX HDE](https://www.arri.com/en/learn-help/learn-help-camera-system/pre-postproduction/file-formats-data-handling/high-density-encoding-hde) | Bit-exact against its ARRIRAW input. A useful architectural reference for lossless offload and preservation. |
| Camera-to-post looks | [ARRI Reference Tool](https://www.arri.com/en/software/postproduction-software/arri-reference-tool), [Blackmagic RAW SDK](https://documents.blackmagicdesign.com/DeveloperManuals/BlackmagicRAW-SDK.pdf), [FilmLight BLG](https://www.filmlight.ltd.uk/workflow/ateverystage.php) | Existing precedents for look files, editable metadata, and preview-to-final grading. Blackmagic's [camera pipeline](https://documents.blackmagicdesign.com/UserManuals/DaVinci_Resolve_17_Reference_Manual.pdf) includes partial demosaicing, illustrating a different choice about where to spend processing. |

## First integration

Use libcamera for sensor setup and frame delivery, and the [Raspberry Pi Camera Tuning Tool](https://github.com/raspberrypi/ctt) for supported calibration. The Pi 5 currently reports zero cameras through `rpicam-hello --list-cameras`. The existing capture API already accepts a source stride on the copied path and release callbacks for tightly packed leased input. An adapter must negotiate CFA phase, bit alignment and packing, record frame sequence and sensor timestamps, and recycle requests only when ownership permits. Begin with the copied path and measure the benefit of leasing after correctness. Use fixture replay for integration tests that do not require a sensor.

Use DNG metadata for camera measurement and calibration. The native DNG/GPR converters retain the source per-plane noise profile when the public scalar tuning matches plane zero. A caller can supply a different scalar pair to request a uniform profile. For desktop rendering, build on [OpenColorIO and ACES configs](https://github.com/AcademySoftwareFoundation/OpenColorIO-Config-ACES) and [AMF](https://docs.acescentral.com/amf/guides/implementation/) where they fit. Use an explicit scene-referred input to the look pipeline. The existing reduced RGB path applies a display curve. Spatial effects such as grain need an operation and seed in addition to a color transform.

Keep stock VC-5 as the deployed GVID baseline. Compare it on the same frames with an existing lossless codec and a reversible Bayer predictor before trialing a new lossy method. Measure exact decode, bytes per sample, Pi 5 resource use, post-edit errors and temporal consistency. Camera ISP tuning, compression and assigning an approved look have different validation targets.

## Pi 5 lossless baseline

This first run used a piped Zstandard CLI. The [later in-process benchmark](stock-next-generation-raw.md#first-work-in-progress) has its own sizes and timing receipts. Zstandard 1.5.4, level 1 and one compression thread were tested frame by frame on five existing 16-bit-word Bayer fixtures. For the byte shuffle, concatenate the even-indexed and odd-indexed bytes of each frame, compress, decompress, then interleave the halves. Full byte equality passed after decoding every fixture in both modes. Rates below exclude the container and calibration.

| Fixture | Plain Zstandard, bits/sample | Byte shuffle + Zstandard, bits/sample |
|---|---:|---:|
| GoPro 12 MP, 14-bit domain | 10.792 | 8.422 |
| GoPro 50 MP, 14-bit domain | 11.371 | 8.334 |
| X2D 100 MP, 16-bit domain, frame 1 | 14.458 | 12.892 |
| X2D 100 MP, 16-bit domain, frame 2 | 14.178 | 12.020 |
| X2D 100 MP, 16-bit domain, frame 3 | 14.162 | 11.997 |

The shuffle saved 11–27% relative to plain Zstandard on these inputs. Timing measured a Python front end and a new Zstandard process with pipes for each compression. That path is a size and fidelity baseline. Its timings do not establish the performance of a native implementation or the recording rate. Differences across the fixtures reflect the combined effects of sample domain, camera, exposure and scene.

Next benchmark candidate: reuse a native compressor with reversible same-color prediction, compare it with the byte-shuffle result and a lossless image codec, and retain stock VC-5 as the lossy comparison. Compare rendered and edited results separately from sample equality.
