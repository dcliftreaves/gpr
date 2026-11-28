# Repository guide

## Start here

| Task | Entry point |
|---|---|
| Build, record, recover or export RAW media | [Production workflow](stock-production.md) |
| Embed the recorder in a camera application | [Capture API](stock-capture-api.md) and [GVID v3 framing](stock-raw-video-format-v3-plus.md) |
| Convert stills and preserve calibration | [SDK API](stock-sdk-api.md) and [SDK parameter JSON](stock-sdk-parameter-json.md) |
| Build or consume a reduced package | [Build profiles](stock-build-profiles.md) |
| Check supported behavior and performance | [Release verification](stock-release-20261121.md) |
| Follow next-generation compatibility and integration work | [Roadmap and compatibility contract](stock-next-generation-raw.md) |
| Understand project direction and research | [Vision](../VISION.md) and [research notes](stock-project-research.md) |

## Code boundaries

| Path | Responsibility |
|---|---|
| `source/lib/vc5_encoder`, `vc5_decoder`, `vc5_common` | VC-5 encode, decode, and shared codec implementation |
| `source/lib/gpr_sdk` | GPR/DNG still conversion and supported camera metadata |
| `source/lib/gpr_video` | GVID container, bounded capture, and preview APIs |
| `source/lib/common/public` | Types shared across SDK and codec layers |
| `source/lib/dng_sdk`, `xmp_core`, and other vendor libraries | Bundled dependencies used by the appropriate CMake targets |
| `source/app` | Native command-line entry points and platform-specific media helpers |
| `tools` | Python workflows, offline conversion, and benchmark or model tooling |
| `tests` | Automated codec, capture, export, and package checks and their fixtures |
| `data/samples` | Small public camera interoperability samples |
| `models` and technical notes under `docs` | Optional reconstruction assets, design records, and experimental evidence |

Use the named build presets and CMake targets when integrating. They define the build boundary. Start new camera adapters as application code that consumes the capture API, with a separate target for platform dependencies. Keep reusable conversion and capture logic in the corresponding library.

## Documentation and experiments

Use the production guide and the dated verification report to establish current support. The detailed optimization notes preserve the input, platform and assumptions of each experiment. Those notes and model assets serve research and reproduction. The [original SDK introduction](stock-original-sdk.md) provides historical context.

When reorganizing files, preserve public headers, installed commands, test fixture paths, package contents, and references from existing PRs and receipts. The first priority is to give each audience a clear entry point. Physical moves should follow verified dependency boundaries.
