#!/usr/bin/env python3
"""Temporal pair-difference Photon Transfer Curve (PTC) sensor noise calibrator.

Fits the physical Poisson-Gaussian sensor noise model:
    Var(y) = alpha(G) * max(y - black_level, 0) + read_sigma(G)^2
across analogue gains G from bit-exact lossless BL01 .gvid frame pairs, and emits
a portable gpr.sensor_noise.v1 JSON profile (used by AN01 and DNG NoiseProfile tag 51041).
"""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))
import raw_media
import stock_video

SCHEMA = "gpr.sensor_noise.v1"


def extract_dng_frames(clip_path: Path, decoder_bin: Path):
    import numpy as np
    import tifffile
    with tempfile.TemporaryDirectory() as td:
        out_dir = Path(td) / "dngs"
        subprocess.run(
            [sys.executable, str(TOOLS_DIR / "stock_video.py"), "extract", str(clip_path),
             "--decoder", str(decoder_bin), "--out-dir", str(out_dir), "--editable", "dng"],
            check=True, capture_output=True, text=True,
        )
        return [tifffile.imread(p).astype(np.float64) for p in sorted(out_dir.glob("*.dng"))]


def analyze_pair_sequence(frames, black_level: float, white_level: float, fixed_read_sigma: float = None):
    """Estimate (read_sigma, alpha_adu_per_e, bins) from consecutive static frame differences."""
    import numpy as np
    if len(frames) < 2:
        raise ValueError("PTC calibration requires at least 2 consecutive static frames per clip")
    diffs = np.stack([frames[i + 1] - frames[i] for i in range(len(frames) - 1)])
    sigs = np.stack([np.maximum(0.0, 0.5 * (frames[i + 1] + frames[i]) - black_level) for i in range(len(frames) - 1)])

    if fixed_read_sigma is not None:
        read_sigma = float(fixed_read_sigma)
    else:
        dark_mask = sigs < max(8.0, 0.01 * (white_level - black_level))
        if dark_mask.sum() >= 500:
            mad_s = 1.4826 * float(np.median(np.abs(diffs[dark_mask]))) / np.sqrt(2.0)
            read_sigma = float(np.sqrt(0.5 * np.mean(np.clip(diffs[dark_mask], -6.0 * max(1.0, mad_s), 6.0 * max(1.0, mad_s)) ** 2)))
        else:
            mad_s = 1.4826 * float(np.median(np.abs(diffs))) / np.sqrt(2.0)
            read_sigma = max(0.5, mad_s)

    max_span = max(32.0, white_level - black_level)
    edges = np.linspace(4.0, 0.92 * max_span, 36)
    bins = []
    for b0, b1 in zip(edges[:-1], edges[1:]):
        m = (sigs >= b0) & (sigs < b1)
        if int(m.sum()) >= 1000:
            s_med = float(np.median(sigs[m]))
            mad_s = float(1.4826 * np.median(np.abs(diffs[m])) / np.sqrt(2.0))
            var_rms = float(0.5 * np.mean(np.clip(diffs[m], -5.0 * max(2.0, mad_s), 5.0 * max(2.0, mad_s)) ** 2))
            bins.append((s_med, var_rms))

    if len(bins) >= 2:
        xs = np.array([b[0] for b in bins], dtype=np.float64)
        ys = np.array([b[1] for b in bins], dtype=np.float64)
        if fixed_read_sigma is not None:
            alpha = float(np.sum(xs * np.maximum(0.0, ys - read_sigma ** 2)) / max(1e-9, np.sum(xs * xs)))
        else:
            slope, intercept = np.polyfit(xs, ys, 1)
            alpha = float(max(1e-4, slope))
            if intercept > 0.25:
                read_sigma = float(np.sqrt(intercept))
    elif len(bins) == 1:
        s0, v0 = bins[0]
        alpha = float(max(1e-4, (v0 - read_sigma ** 2) / max(1.0, s0)))
    else:
        alpha = 0.1

    denom = max(1.0, white_level - black_level)
    dng_s = alpha / denom
    dng_o = (read_sigma / denom) ** 2
    return {
        "read_sigma_adu": round(read_sigma, 5),
        "alpha_adu_per_e": round(alpha, 5),
        "dng_noise_profile_S": dng_s,
        "dng_noise_profile_O": dng_o,
        "bins": [[round(x, 2), round(y, 4)] for x, y in bins],
    }


def fit_linear_gain_model(points):
    """Fit alpha(G) = alpha_slope * G and read_sigma(G) = read_slope * G + read_intercept."""
    import numpy as np
    gs = np.array([float(p["gain"]) for p in points], dtype=np.float64)
    alphas = np.array([float(p["alpha_adu_per_e"]) for p in points], dtype=np.float64)
    reads = np.array([float(p["read_sigma_adu"]) for p in points], dtype=np.float64)
    alpha_slope = float(np.sum(gs * alphas) / max(1e-9, np.sum(gs * gs)))
    if len(gs) >= 2 and np.ptp(gs) > 1e-3:
        r_slope, r_int = np.polyfit(gs, reads, 1)
        read_slope = float(max(0.0, r_slope))
        read_intercept = float(max(0.1, r_int))
    else:
        read_slope = 0.0
        read_intercept = float(reads[0])
    return {
        "alpha_per_unit_gain": round(alpha_slope, 6),
        "read_sigma_slope": round(read_slope, 6),
        "read_sigma_intercept": round(read_intercept, 6),
    }


def imx477_reference_profile():
    """Empirically measured Pi 5 Sony IMX477 12-bit noise profile (2x2 binned & full 12.3MP)."""
    return {
        "schema": SCHEMA,
        "sensor": "Sony IMX477 (Raspberry Pi HQ Camera)",
        "sample_bits": 12,
        "black_level": 256,
        "white_level": 4095,
        "modes": {
            "binned_2x2": {
                "max_width": 2028,
                "alpha_per_unit_gain": 0.0947,
                "read_sigma_slope": 0.2600,
                "read_sigma_intercept": 0.8200,
            },
            "full_12mp": {
                "max_width": 4056,
                "alpha_per_unit_gain": 0.4180,
                "read_sigma_slope": 0.7000,
                "read_sigma_intercept": 0.8500,
            },
        },
    }


def cmd_analyze(args):
    from gpr_cam import find_binary
    decoder = find_binary("stock_video", args.decoder_bin)
    points = []
    for spec in args.clip:
        if "=" in spec:
            g_str, path_str = spec.split("=", 1)
            gain = float(g_str)
            cpath = Path(path_str)
        else:
            cpath = Path(spec)
            with cpath.open("rb") as f:
                hdr = stock_video.read_header(f)
                recs = list(stock_video.records(f, hdr))
            gain = float((recs[0].get("metadata") or {}).get("analogue_gain", 1.0)) if recs else 1.0
        frames = extract_dng_frames(cpath, decoder)
        res = analyze_pair_sequence(frames, args.black_level, args.white_level)
        res["gain"] = gain
        res["clip"] = str(cpath)
        points.append(res)

    model = fit_linear_gain_model(points)
    out = {
        "schema": SCHEMA,
        "sensor": args.sensor_name,
        "sample_bits": args.sample_bits,
        "black_level": args.black_level,
        "white_level": args.white_level,
        "linear_gain_model": model,
        "measurements": points,
    }
    text = json.dumps(out, indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    print(text, end="")


def pack_dng_gain_map_opcode_list(phase_grids, width: int, height: int) -> bytes:
    """Pack 1 (all-plane) or 4 (per-CFA-phase) 2D float GainMap grids into DNG 1.4 OpcodeList2 bytes."""
    records = []
    if len(phase_grids) == 1:
        g = phase_grids[0]
        rows, cols = len(g), len(g[0])
        dv = 1.0 / max(1, rows - 1)
        dh = 1.0 / max(1, cols - 1)
        area = struct.pack(">8I", 0, 0, height, width, 0, 1, 1, 1)
        flat = [float(v) for row in g for v in row]
        grid = struct.pack(f">2I4dI{len(flat)}f", rows, cols, dv, dh, 0.0, 0.0, 1, *flat)
        body = area + grid
        records.append(struct.pack(">4I", 9, 0x01040000, 0, len(body)) + body)
    elif len(phase_grids) == 4:
        for phase, g in enumerate(phase_grids):
            sy, sx = phase // 2, phase % 2
            rows, cols = len(g), len(g[0])
            dv = 1.0 / max(1, rows - 1)
            dh = 1.0 / max(1, cols - 1)
            area = struct.pack(">8I", sy, sx, height, width, 0, 1, 2, 2)
            flat = [float(v) for row in g for v in row]
            grid = struct.pack(f">2I4dI{len(flat)}f", rows, cols, dv, dh, 0.0, 0.0, 1, *flat)
            body = area + grid
            records.append(struct.pack(">4I", 9, 0x01040000, 0, len(body)) + body)
    else:
        raise ValueError("phase_grids must contain 1 or 4 2D gain grids")
    return struct.pack(">I", len(records)) + b"".join(records)


def compute_flat_field_gain_maps(frames, black_level: float, grid_rows: int = 16, grid_cols: int = 16):
    """Compute 4 center-normalized CFA-phase GainMap grids from static flat-field Bayer frames."""
    import numpy as np
    avg = np.mean(np.stack(frames, axis=0), axis=0)
    sig = np.maximum(1.0, avg - float(black_level))
    h, w = sig.shape
    phase_grids = []
    for phase in range(4):
        sy, sx = phase // 2, phase % 2
        sub = sig[sy::2, sx::2]
        sh, sw = sub.shape
        grid = np.ones((grid_rows, grid_cols), dtype=np.float64)
        ry = max(1, sh // (4 * max(1, grid_rows - 1)))
        rx = max(1, sw // (4 * max(1, grid_cols - 1)))
        for r in range(grid_rows):
            yc = int(round(r * (sh - 1) / max(1, grid_rows - 1)))
            y0, y1 = max(0, yc - ry), min(sh, yc + ry + 1)
            for c in range(grid_cols):
                xc = int(round(c * (sw - 1) / max(1, grid_cols - 1)))
                x0, x1 = max(0, xc - rx), min(sw, xc + rx + 1)
                grid[r, c] = float(np.median(sub[y0:y1, x0:x1]))
        cr0, cr1 = max(0, grid_rows // 2 - 1), min(grid_rows, grid_rows // 2 + 1)
        cc0, cc1 = max(0, grid_cols // 2 - 1), min(grid_cols, grid_cols // 2 + 1)
        center_ref = float(np.mean(grid[cr0:cr1, cc0:cc1]))
        gains = np.clip(center_ref / np.maximum(1.0, grid), 0.25, 8.0)
        phase_grids.append([[round(float(gains[r, c]), 6) for c in range(grid_cols)] for r in range(grid_rows)])
    return phase_grids


def cmd_flat_field(args):
    from gpr_cam import find_binary
    decoder = find_binary("stock_video", args.decoder_bin)
    frames = extract_dng_frames(args.clip, decoder)
    h, w = frames[0].shape
    grids = compute_flat_field_gain_maps(frames, args.black_level, args.grid_rows, args.grid_cols)
    op_bytes = pack_dng_gain_map_opcode_list(grids, w, h)

    if args.base_metadata:
        meta = json.loads(args.base_metadata.read_text())
        meta["image"] = [t for t in meta["image"] if t["code"] != 51009] + [
            raw_media.record(51009, 7, len(op_bytes), op_bytes)
        ]
        raw_media.validate(meta)
        out_obj = meta
    else:
        out_obj = {
            "schema": "gpr.flat_field_gain_map.v1",
            "width": w,
            "height": h,
            "grid_rows": args.grid_rows,
            "grid_cols": args.grid_cols,
            "phase_gain_maps": grids,
            "dng_tag_51009": raw_media.record(51009, 7, len(op_bytes), op_bytes),
        }
    text = json.dumps(out_obj, indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    print(text, end="")


def cmd_imx477_default(args):
    text = json.dumps(imx477_reference_profile(), indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    print(text, end="")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    a = sub.add_parser("analyze", help="Fit Poisson-Gaussian PTC noise curve from static BL01 .gvid clips")
    a.add_argument("clip", nargs="+", help="BL01 .gvid clip path or GAIN=path.gvid (e.g. 4.0=lit_g4.gvid)")
    a.add_argument("--sample-bits", type=int, default=12)
    a.add_argument("--black-level", type=float, default=256.0)
    a.add_argument("--white-level", type=float, default=4095.0)
    a.add_argument("--sensor-name", default="Custom Sensor")
    a.add_argument("--decoder-bin", type=Path)
    a.add_argument("--output", type=Path)

    d = sub.add_parser("imx477-profile", help="Emit the empirically measured Sony IMX477 12-bit noise profile")
    d.add_argument("--output", type=Path)

    ff = sub.add_parser("flat-field", help="Compute 4-plane DNG OpcodeList2 GainMap from a uniform BL01 flat-field clip")
    ff.add_argument("clip", type=Path)
    ff.add_argument("--black-level", type=float, default=256.0)
    ff.add_argument("--grid-rows", type=int, default=16)
    ff.add_argument("--grid-cols", type=int, default=16)
    ff.add_argument("--base-metadata", type=Path, help="Optional gpr.raw_metadata.v1 JSON to inject tag 51009 into")
    ff.add_argument("--decoder-bin", type=Path)
    ff.add_argument("--output", type=Path)

    args = p.parse_args()
    {"analyze": cmd_analyze, "imx477-profile": cmd_imx477_default, "flat-field": cmd_flat_field}[args.cmd](args)


if __name__ == "__main__":
    main()
