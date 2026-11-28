# Roadmap for the still and video RAW pipeline

The product is a camera workflow with three deliverables from a shot: editable sensor data, a calibrated rendering, and the look approved at capture or in post. Stills and video share calibration, rendering and creative controls. Video adds real sensor timing, temporal stability and recording recovery. The current VC-5/GVID release is the starting point for deployment and the baseline for comparisons.

## Compatibility contract for the next release

| Surface | Release rule | Evidence or remaining work |
|---|---|---|
| Existing GoPro GPR files | Preserve decoded sensor words for supported stock formats. Version display recipes independently so rendering improvements can be evaluated on their own. | The SDK test compares six public camera files with hashes produced by the original GoPro SDK at commit `446c736a`. |
| New stock GPR files | Emit conventional GPR for stock-compatible capture modes. | On macOS the release workflow also re-encodes all six samples and compares Bayer output from the new and original readers. Expanded input geometries and third-party editors need independent qualification. |
| GVID recordings | Continue reading stock v2/v3 and retain v3 completion and recovery semantics. Historical fused v1 requires its own reader or an explicit migration route. | Existing tests cover v2 and v3. Inventory v1 artifacts and decoder revisions before promising migration. |
| Future capture and looks | Keep sensor timestamps and calibration bound to the capture. Carry optional looks, optical profiles, grain seeds and model references as versioned metadata or sidecars. | First prove an older reader can decode the underlying stock frames, a newer reader can reproduce an approved look, and a remux preserves unknown optional data. Test with the optional assets unavailable. |
| New compression or required processing | Give new decoding requirements an explicit profile or format version. Supply stock-compatible exports with their sample domain and loss generation documented. | Test capability detection, rejection by unsupported readers, calibrated export, and recovery before enabling a new writer by default. |
| SDK and tools | Preserve supported CLI behavior and existing C entry points. Introduce sized/versioned structures or new functions for future extensions. | The 0.2 static SDK already requires clients to rebuild. File compatibility and binary ABI compatibility have separate release tests. |

Start with the offline corpus while hardware is unavailable. Use whole-shoot holdouts for comparisons, and record original input identities, calibration provenance, codec settings and render versions. Then qualify sensor delivery, recording durability and power interruption on hardware.

## 1. Connect one real camera and establish the reference

Connect a supported sensor and lens to the Pi 5. Use libcamera for request handling and Raspberry Pi Camera Tuning Tool for available ISP measurements. Feed the camera's RAW stream into the existing GVID API. Start with copied buffers and measure where a lease or native format conversion earns its complexity.

Record the negotiated mode and actual exposure, gain and timestamps. Verify Bayer phase, packing, significant bits, stride, crop and orientation with known targets. Preserve the original sequence numbers so a missing sensor frame cannot be confused with a software overrun. Produce synchronized RAW and ISP reference captures for preview/render comparison.

Collect repeat darks and flats at representative gains and exposures, chart and geometry images, paired RAW/processed stills, and real clips with motion, exposure transitions, saturated highlights, deep shadows and fine texture. Record provenance and keep held-out scenes distinct from tuning data. Use existing X2D stills for an independent high-resolution still/export check.

**Exit:** A clean checkout can record, reopen and recover a real clip and produce an editable still. The report accounts for each frame from sensor delivery through final storage flush, with Pi 5 throughput, latency, memory and thermal conditions. Claim 24 fps only for a live mode that sustains it under the agreed conditions.

## 2. Preserve calibration and define a scene-referred rendering

Carry measured black/white levels, per-channel noise, shading, color and geometry with their units, coordinate systems and profile identity. Use DNG fields where the semantics agree. Audit the existing DNG noise-profile collapse to one function and prove round trips before using these parameters for compression. Start with measurable lens shading, distortion and color; add field-dependent blur or spectral profiling when experiments identify a concrete limitation.

Produce one scene-referred desktop master with a defined color space and render it through a pinned OpenColorIO configuration. Keep preview approximation and output transforms explicit. Compare color and detail against charts, and the preview against the desktop render. Keep the source calibration alongside the original RAW even when an output applies a correction.

**Exit:** A second developer can rerender a still and a clip from the documented profile, with agreed color, exposure and geometry tolerances. Missing calibration is surfaced and uses an explicit fallback.

## 3. Find a defensible compression operating point

Compare bit-exact prediction and an established lossless image codec against stock VC-5 on identical Bayer inputs. Account for sample domain and side metadata. Measure bytes per sample, latency distribution, memory, sustained write bandwidth and recovery on Pi 5. Treat commercial JPEG XS RAW/TicoRAW as a separate target for comparison when SDK access is practical.

Use the lossless result as the reference for any lossy experiment. Test quantization against exposure and white-balance changes, alternate demosaicing, flat-field and burst averages, detail, and motion. Measure structured bias and flicker as well as overall error. Select quality and data-rate limits by supported camera mode. Trial noise-aware loss only when it improves the measured rate–quality tradeoff.

**Exit:** Publish the Pareto comparison, exactness contract, and known failure cases. Define how the recorder behaves at its bandwidth ceiling. An experimental codec reaches the default path only after outperforming the deployed baseline for a defined use case and passing cross-reader and interrupted-recording checks.

## 4. Make creative intent portable

Start with two outputs from the same RAW: a calibrated reference and one creator-approved look. Use approved edits across a spread of scenes to fit tone, color, and highlight behavior. Use ACES/OCIO transforms and metadata where applicable. Represent spatial effects, grain, masks and shot adjustments with explicit application settings tied to the capture. Pin versions, working domain, assets, and deterministic seeds. Check edits on a held-out scene and a moving clip with the creator.

Support a capture preview and a final render using the same look definition. Measure how faithfully the preview represents the desktop result. Evaluate learned denoising, reconstruction or preference suggestions as optional operations using the calibrated reference as a control. Record model identity and accepted decisions alongside the recipe.

**Exit:** Another operator can reopen the same shoot, reproduce the approved still and video, change the look, and recover the calibrated starting point. Repeated renders meet declared numerical tolerances and temporal checks.

## 5. Productize integration and releases

Give camera developers one documented capture adapter and camera profile example. Give photographers one coherent path to record, verify, recover, render and export. Maintain stock GPR interoperability and test supported GVID readers across releases. Publish data and code needed to reproduce public results and record privacy-safe summaries of private fixtures.

Qualify installation, sustained recording, damaged files, power interruption on target storage, bounded memory, and export into independent tools. Benchmark board revision, sensor mode and media together. Bring a second camera into the pipeline to check which assumptions were specific to the first sensor and lens.

**Exit:** A third party can integrate a supported camera and rerun the release checks. The support matrix states the exact modes, hardware, outputs and limits tested.

## First work in progress

The [camera pipeline review](stock-camera-pipeline-review.md) records which capture, tuning, compression and look tools already exist. Pi 5 currently has camera tooling but enumerates zero sensors. The existing RAW fixtures support a reversible compression comparison while a physical module is unavailable. The benchmark compares plain Zstandard, byte shuffling, and reversible horizontal deltas between same-color Bayer sites followed by shuffling. It calls libzstd in process and verifies exact sample recovery. This is an experiment outside the recording format.

| Pi 5 input | Plain Zstd | Byte shuffle | Same-color delta + shuffle | Delta + shuffle encode |
|---|---:|---:|---:|---:|
| 12 MP GoPro | 10.79 | 8.42 | 8.46 | 100 ms |
| 50 MP GoPro | 11.37 | 8.34 | 7.72 | 401 ms |
| 100 MP X2D, three frames | 14.16–14.46 | 12.00–12.89 | 10.70–11.22 | 702–716 ms |

Sizes are compressed bits per Bayer sample and exclude metadata and framing. All 15 combinations decoded exactly. Timings are per-input medians including the NumPy transform and in-process Zstandard 1.5.4 level 1 compression. They exclude file I/O, decode and final storage flushing. A separate Pi 5 check exercised two-column and odd-width rows and unsigned wrap at 0 and 65535. See the [numeric receipt](stock-next-generation-evidence/pi5-bayer-lossless.jsonl).

The Bayer predictor improves payload size by roughly 7% at 50 MP and 11–13% across these 100 MP frames compared with shuffling. The 12 MP result grew slightly. Adding the predictor also increased total encode time on every tested input. Keep it as a benchmark candidate. Byte shuffling alone encoded the 12 MP fixture in 58 ms, above the 41.7 ms frame interval for 24 fps before capture or storage. The [stock VC-5 Q3 run](stock-release-20261121.md) reached 24 fps replay at roughly 2.31 bits per sample on the same 12 MP fixture with a different fidelity contract. Use stock VC-5 for the first live integration and keep the lossless baseline for reference captures and later codec evaluation.

To rerun, install NumPy and the Zstandard shared library and supply a tightly packed little-endian Bayer file and its geometry:

```sh
python3 tools/benchmark_bayer_lossless.py --width 4096 --height 3072 frame.raw
```

## Twelve-hour implementation plan

Use one developer-day to qualify the existing still and video paths and decide which extension deserves implementation first. Time boxes are engineering estimates. Use the existing GoPro stills and X2D sequence throughout, keeping private source images local.

| Elapsed hours | Work | Evidence required at handoff |
|---|---|---|
| 0–1 | Restore the release build and exercise the current compatibility checks. | Record the tested revision, SDK test count and hosted jobs that pass or fail. Preserve the legacy GPR and GVID fixtures. |
| 1–3 | Trace camera calibration through original metadata, capture, editable DNG/GPR export and native SDK conversion. Include CFA, black/white levels, color matrices, white balance and per-plane noise. | Produce a field-by-field comparison for a GoPro and an X2D input. Distinguish absent source fields from lost fields. Add a regression fixture for each confirmed loss. |
| 3–6 | Replay a fixed 50-frame X2D sequence at candidate crops and stock Q3/Q4. Decode each output and compare the same pixels against a matched uncompressed reference. | Record geometry, frame IDs, bits/sample and per-channel error in shadows, midtones and highlights. Repeat the comparison after the same exposure lift and white balance. Retain difficult frames for inspection. |
| 6–8 | Render a neutral reference and one versioned creator look from the same decoded sequence. Export a ProRes viewing copy with FFmpeg. | Save the recipe, color space, tool versions and render tolerances. Repeat the render, verify frame count and timestamps, and compare frame-to-frame errors with the reference for flicker. |
| 8–10 | Replay the most promising modes on Raspberry Pi 5 with capture queues and storage enabled. | Report frame count, sustained fps, p50/p95 frame times, file size, peak memory and dropped frames with the board and storage configuration. Compare against 41.7 ms/frame for 24 fps. Label results as replay. |
| 10–12 | Rerun old-reader/new-writer and new-reader/old-writer checks, package the SDK, and repeat the documented workflow from a clean install. | Attach a reproducible command and result for each supported mode. Record outstanding failures and select the next change using measured fidelity, speed and compatibility. |

At hour 3, prioritize any loss of source calibration before judging creative renders. At hour 6, select the Pi candidates using the measured rate and error. If full-resolution throughput misses the target, qualify a crop or lower-resolution mode and keep the full-resolution measurement. At hour 12, qualify only the paths actually exercised. Sensor readout, lens calibration and sustained recording on an X2D require separate hardware measurements.

### First calibration result

Across the six bundled GoPro GPRs, DNG NoiseProfile contains one scale/offset pair per file. All 21 Adobe-converted X2D DNGs in the local ISO-stratified collection contain three pairs per file. This metadata inventory describes the converted X2D files. It does not establish which coefficients came directly from the camera.

A synthetic three-plane DNG reproduced a native still-converter error: the first GPR retained only plane zero. The native DNG rewrite and DNG/GPR conversions now carry the complete source profile when the caller keeps the source noise tuning. The public tuning structure still exposes its original scalar pair. The release tests check coefficient preservation in native still conversion and in GVID editable exports. The complete calibration and rendering comparison on the real sequence remains open.
