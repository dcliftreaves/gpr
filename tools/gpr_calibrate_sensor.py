#!/usr/bin/env python3
"""Physical sensor & lens calibration suite for GVID / CinemaDNG RAW cameras.

Subcommands:
  - analyze         : Fit Poisson-Gaussian Photon Transfer Curve (PTC) across analogue gains
  - imx477-profile  : Emit empirically measured Sony IMX477 12-bit noise profile
  - flat-field      : Compute 4-CFA-phase DNG OpcodeList2 GainMap (tag 51009)
  - dark-frame      : Measure per-CFA BlackLevel (tag 50714), read noise, DSNU & static
                      defect-pixel DNG OpcodeList1 FixBadPixelsList (tag 51008)
  - color-chart     : Fit Single- or Dual-Illuminant DNG ColorMatrix1/2 (50721/50722) +
                      ForwardMatrix1/2 (50964/50965) from 24-patch ColorChecker BL01 clips
  - lens-geometry   : Measure radial distortion & R/B lateral chromatic aberration from a
                      checkerboard BL01 clip into DNG OpcodeList3 WarpRectilinear (tag 51022)
  - compile-profile : Bundle dark, flat-field, color, geometry & noise calibrations into a
                      single gpr.camera_profile.v1 JSON loaded directly by gpr_libcamera_app
"""
import argparse
import json
import math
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
PROFILE_SCHEMA = "gpr.camera_profile.v1"

D50_XYZ = (0.96422, 1.00000, 0.82521)

# X-Rite 24-Patch ColorChecker Classic reference CIE XYZ (D50, 2-degree observer, BabelColor average)
COLORCHECKER_24_XYZ_D50 = [
    (0.11518, 0.10080, 0.05089), (0.39108, 0.35612, 0.21209), (0.17954, 0.18944, 0.27042),
    (0.10668, 0.13479, 0.05375), (0.25285, 0.24033, 0.33583), (0.31317, 0.42723, 0.35518),
    (0.37625, 0.29747, 0.04877), (0.13610, 0.11906, 0.29664), (0.28275, 0.19329, 0.10860),
    (0.08802, 0.06441, 0.11284), (0.34353, 0.44089, 0.08832), (0.46652, 0.42581, 0.06415),
    (0.08358, 0.06110, 0.22854), (0.14608, 0.23385, 0.07549), (0.20519, 0.11710, 0.03847),
    (0.56958, 0.59109, 0.07720), (0.29812, 0.19376, 0.23210), (0.14191, 0.19514, 0.29829),
    (0.86935, 0.90015, 0.72892), (0.56867, 0.59001, 0.48594), (0.34890, 0.36200, 0.29892),
    (0.19126, 0.19835, 0.16386), (0.08670, 0.08982, 0.07495), (0.03030, 0.03137, 0.02639),
]


def extract_dng_frames(clip_path: Path, decoder_bin: Path, render_pipe_bin: Path = None):
    import numpy as np
    import tifffile

    if render_pipe_bin is None and decoder_bin is not None:
        cand = decoder_bin.parent / "gpr_render_pipe"
        if not cand.is_file():
            cand = decoder_bin.parents[2] / "gpr_render_pipe" if len(decoder_bin.parents) > 2 else cand
        if cand.is_file():
            render_pipe_bin = cand

    if render_pipe_bin is not None and render_pipe_bin.is_file():
        with clip_path.open("rb") as f:
            hdr = stock_video.read_header(f)
            entries = stock_video.scan_index(f, hdr)
        w, h, bits, cfa = hdr["width"], hdr["height"], hdr["sample_bits"], hdr["bayer"]
        frames = []
        for e in entries:
            raw_b = subprocess.check_output([
                str(render_pipe_bin), "--decode-slice", str(clip_path),
                "--offset", str(e["payload_offset"]), "--size", str(e["bytes"]),
                "--width", str(w), "--height", str(h), "--sample-bits", str(bits), "--cfa", str(cfa),
            ])
            frames.append(np.frombuffer(raw_b, dtype="<u2").reshape(h, w).astype(np.float64))
        if frames:
            return frames

    with tempfile.TemporaryDirectory() as td:
        out_dir = Path(td) / "dngs"
        subprocess.run(
            [sys.executable, str(TOOLS_DIR / "stock_video.py"), "extract", str(clip_path),
             "--decoder", str(decoder_bin), "--out-dir", str(out_dir), "--editable", "dng"],
            check=True, capture_output=True, text=True,
        )
        return [tifffile.imread(p).astype(np.float64) for p in sorted(out_dir.glob("*.dng"))]


def _read_clip_cfa_and_bits(clip_path: Path):
    with clip_path.open("rb") as f:
        hdr = stock_video.read_header(f)
    return hdr["bayer"], hdr["sample_bits"], hdr["width"], hdr["height"]


def _pack_srational_array(vals, denom: int = 10000) -> bytes:
    pairs = []
    for v in vals:
        pairs.extend((int(round(float(v) * denom)), denom))
    return struct.pack(f"<{len(pairs)}i", *pairs)


def _pack_urational_array(vals, denom: int = 100) -> bytes:
    pairs = []
    for v in vals:
        pairs.extend((max(0, int(round(float(v) * denom))), denom))
    return struct.pack(f"<{len(pairs)}I", *pairs)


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


# ---- 1. Flat-Field Lens Shading (DNG OpcodeList2 GainMap, Tag 51009) ----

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


def compute_flat_field_gain_maps(frames, black_level: float, grid_rows: int = 16, grid_cols: int = 16,
                                 mode: str = "radial", return_diagnostics: bool = False):
    """Compute 4 center-normalized CFA-phase GainMap grids from static flat-field Bayer frames.

    When mode='radial' (default), decomposes log-intensity into asymmetric illumination tilt
    (u, v, u*v — from an angled monitor, window, or uneven wall, which is discarded) and
    even-symmetric optical vignetting + CRA color shading (u^2, v^2, u^2*v^2, u^4, v^4),
    enforcing physical gain >= 1.0 everywhere. Pass mode='raw' only for calibrated integrating spheres.
    """
    import numpy as np
    if mode not in ("radial", "raw"):
        raise ValueError(f"Unsupported flat-field mode {mode!r} (expected 'radial' or 'raw')")
    avg = np.mean(np.stack(frames, axis=0), axis=0)
    if isinstance(black_level, (list, tuple)):
        bl_map = np.zeros_like(avg)
        for ph in range(4):
            bl_map[(ph // 2)::2, (ph % 2)::2] = float(black_level[ph])
        sig = np.maximum(1.0, avg - bl_map)
    else:
        sig = np.maximum(1.0, avg - float(black_level))

    u_1d = np.linspace(-1.0, 1.0, grid_cols, dtype=np.float64) if grid_cols > 1 else np.zeros(1)
    v_1d = np.linspace(-1.0, 1.0, grid_rows, dtype=np.float64) if grid_rows > 1 else np.zeros(1)
    vv, uu = np.meshgrid(v_1d, u_1d, indexing="ij")
    u2, v2 = uu * uu, vv * vv
    X_design = np.column_stack([
        np.ones(uu.size),
        uu.reshape(-1), vv.reshape(-1), (uu * vv).reshape(-1),
        u2.reshape(-1), v2.reshape(-1), (u2 * v2).reshape(-1),
        (u2 * u2).reshape(-1), (v2 * v2).reshape(-1),
    ])

    phase_grids = []
    max_tilt_ratio = 0.0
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

        log_g = np.log(np.maximum(1.0, grid)).reshape(-1)
        coef, _, _, _ = np.linalg.lstsq(X_design, log_g, rcond=None)
        tilt_field = coef[1] * uu + coef[2] * vv + coef[3] * (uu * vv)
        tilt_span = float(np.exp(np.max(tilt_field) - np.min(tilt_field)) - 1.0)
        max_tilt_ratio = max(max_tilt_ratio, tilt_span)

        if mode == "raw":
            cr0, cr1 = max(0, grid_rows // 2 - 1), min(grid_rows, grid_rows // 2 + 1)
            cc0, cc1 = max(0, grid_cols // 2 - 1), min(grid_cols, grid_cols // 2 + 1)
            center_ref = float(np.mean(grid[cr0:cr1, cc0:cc1]))
            gains = np.clip(center_ref / np.maximum(1.0, grid), 0.25, 8.0)
        else:
            sym_drop = -(
                coef[4] * u2 + coef[5] * v2 + coef[6] * (u2 * v2)
                + coef[7] * (u2 * u2) + coef[8] * (v2 * v2)
            )
            gains = np.clip(np.exp(np.maximum(0.0, sym_drop)), 1.0, 8.0)
        phase_grids.append([[round(float(gains[r, c]), 6) for c in range(grid_cols)] for r in range(grid_rows)])

    if return_diagnostics:
        return phase_grids, {
            "flat_mode": mode,
            "illumination_tilt_pct": round(100.0 * max_tilt_ratio, 2),
        }
    return phase_grids


def cmd_flat_field(args):
    from gpr_cam import find_binary
    decoder = find_binary("stock_video", args.decoder_bin)
    frames = extract_dng_frames(args.clip, decoder)
    h, w = frames[0].shape
    flat_mode = getattr(args, "flat_mode", "radial") or "radial"
    grids, diag = compute_flat_field_gain_maps(
        frames, args.black_level, args.grid_rows, args.grid_cols, mode=flat_mode, return_diagnostics=True,
    )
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
            "flat_mode": diag["flat_mode"],
            "illumination_tilt_pct": diag["illumination_tilt_pct"],
            "phase_gain_maps": grids,
            "dng_tag_51009": raw_media.record(51009, 7, len(op_bytes), op_bytes),
        }
    text = json.dumps(out_obj, indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    print(text, end="")


# ---- 2. Dark-Frame & Static Defect Map (BlackLevel Tag 50714 + OpcodeList1 FixBadPixelsList Tag 51008) ----

def pack_dng_fix_bad_pixels_list(coords, cfa: str = "BGGR") -> bytes:
    """Pack sorted (row, col) defect coordinates into DNG 1.4 OpcodeList1 FixBadPixelsList (Opcode 5)."""
    bayer_phase = {"GRBG": 0, "GBRG": 1, "RGGB": 2, "BGGR": 3}.get(cfa.upper(), 3)
    pts = sorted((int(r), int(c)) for r, c in coords)
    body = struct.pack(">3I", bayer_phase, len(pts), 0) + b"".join(struct.pack(">2I", r, c) for r, c in pts)
    return struct.pack(">I", 1) + struct.pack(">4I", 5, 0x01040000, 1, len(body)) + body


def analyze_dark_frames(frames, cfa: str = "BGGR", sigma_mult: float = 8.0,
                        min_excess_adu: float = 12.0, max_defects: int = 4096):
    """Compute 4-phase BlackLevel, temporal read_sigma, spatial DSNU, and persistent defect coordinates."""
    import numpy as np
    stack = np.stack([f.astype(np.float64) for f in frames], axis=0)
    avg = np.mean(stack, axis=0)

    black_4 = []
    dsnu_4 = []
    local_baseline = np.zeros_like(avg)
    for ph in range(4):
        sy, sx = ph // 2, ph % 2
        sub = avg[sy::2, sx::2]
        med = float(np.median(sub))
        mad = float(1.4826 * np.median(np.abs(sub - med)))
        black_4.append(round(med, 4))
        dsnu_4.append(round(mad, 5))
        pad = np.pad(sub, 1, mode="edge")
        nbrs = np.stack([
            pad[0:-2, 0:-2], pad[0:-2, 1:-1], pad[0:-2, 2:],
            pad[1:-1, 0:-2],                  pad[1:-1, 2:],
            pad[2:,   0:-2], pad[2:,   1:-1], pad[2:,   2:],
        ], axis=0)
        local_baseline[sy::2, sx::2] = np.median(nbrs, axis=0)

    if len(frames) >= 2:
        diffs = stack[1:] - stack[:-1]
        mad_t = max(0.5, float(1.4826 * np.median(np.abs(diffs)) / math.sqrt(2.0)))
        read_sigma = float(np.sqrt(0.5 * np.mean(np.clip(diffs, -6.0 * mad_t, 6.0 * mad_t) ** 2)))
    else:
        read_sigma = float(np.mean(dsnu_4))

    eff_std = max(read_sigma / math.sqrt(max(1, len(frames))), float(np.mean(dsnu_4)), 0.5)
    thresh = max(float(min_excess_adu), float(sigma_mult) * eff_std)

    dev = np.abs(avg - local_baseline)
    cand_ys, cand_xs = np.where(dev >= thresh)
    defects = []
    min_frames = max(1, int(math.ceil(0.75 * len(frames))))
    for y, x in zip(cand_ys.tolist(), cand_xs.tolist()):
        per_frame_dev = np.abs(stack[:, y, x] - local_baseline[y, x])
        if int(np.sum(per_frame_dev >= 0.6 * thresh)) >= min_frames:
            defects.append((float(dev[y, x]), int(y), int(x)))

    defects.sort(reverse=True)
    coords = sorted((y, x) for _, y, x in defects[:max_defects])
    op_bytes = pack_dng_fix_bad_pixels_list(coords, cfa)
    return {
        "schema": "gpr.dark_calibration.v1",
        "width": int(avg.shape[1]),
        "height": int(avg.shape[0]),
        "cfa": cfa,
        "frames_analyzed": len(frames),
        "black_level_4": black_4,
        "read_sigma_adu": round(read_sigma, 5),
        "dsnu_adu_4": dsnu_4,
        "defect_threshold_adu": round(thresh, 3),
        "defect_count": len(coords),
        "defect_coords": [[r, c] for r, c in coords],
        "dng_tag_50714": raw_media.record(50714, 5, 4, _pack_urational_array(black_4, 100)),
        "dng_tag_51008": raw_media.record(51008, 7, len(op_bytes), op_bytes),
    }


def cmd_dark_frame(args):
    from gpr_cam import find_binary
    decoder = find_binary("stock_video", args.decoder_bin)
    cfa, _, _, _ = _read_clip_cfa_and_bits(args.clip)
    base_frames = extract_dng_frames(args.clip, decoder)
    report = analyze_dark_frames(
        base_frames, cfa=cfa, sigma_mult=args.sigma_mult, min_excess_adu=args.min_excess_adu,
    )
    if args.high_gain_clip:
        hi_frames = extract_dng_frames(args.high_gain_clip, decoder)
        hi_rep = analyze_dark_frames(
            hi_frames, cfa=cfa, sigma_mult=args.sigma_mult, min_excess_adu=args.min_excess_adu,
        )
        merged = sorted({tuple(pt) for pt in report["defect_coords"]} | {tuple(pt) for pt in hi_rep["defect_coords"]})
        op_bytes = pack_dng_fix_bad_pixels_list(merged, cfa)
        report["high_gain_read_sigma_adu"] = hi_rep["read_sigma_adu"]
        report["defect_count"] = len(merged)
        report["defect_coords"] = [[r, c] for r, c in merged]
        report["dng_tag_51008"] = raw_media.record(51008, 7, len(op_bytes), op_bytes)

    if args.base_metadata:
        meta = json.loads(args.base_metadata.read_text())
        drop_codes = {50714, 51008}
        extra = [report["dng_tag_50714"]]
        if report["defect_count"] > 0:
            extra.append(report["dng_tag_51008"])
        meta["image"] = [t for t in meta["image"] if t["code"] not in drop_codes] + extra
        raw_media.validate(meta)
        out_obj = meta
    else:
        out_obj = report

    text = json.dumps(out_obj, indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    print(text, end="")


# ---- 3. Dual-Illuminant 24-Patch ColorChecker Calibration (Tags 50721/50722, 50778/50779, 50964/50965) ----

def _bayer_to_half_rgb(avg_bayer, cfa: str, black_4):
    import numpy as np
    cfa = cfa.upper()
    p = [avg_bayer[(ph // 2)::2, (ph % 2)::2] - float(black_4[ph]) for ph in range(4)]
    if cfa == "RGGB":
        r, g, b = p[0], 0.5 * (p[1] + p[2]), p[3]
    elif cfa == "BGGR":
        b, g, r = p[0], 0.5 * (p[1] + p[2]), p[3]
    elif cfa == "GRBG":
        g, r, b = 0.5 * (p[0] + p[3]), p[1], p[2]
    elif cfa == "GBRG":
        g, b, r = 0.5 * (p[0] + p[3]), p[1], p[2]
    else:
        raise ValueError(f"Unsupported CFA {cfa}")
    return np.maximum(0.0, np.stack([r, g, b], axis=-1))


def extract_colorchecker_24_patches(avg_bayer, cfa: str, black_4=None, grid_box=None):
    """Extract 24 linear (R,G,B) patch means from a 6x4 ColorChecker (via explicit box or 4 corner fiducials)."""
    import numpy as np
    if black_4 is None:
        black_4 = [256.0, 256.0, 256.0, 256.0]
    rgb = _bayer_to_half_rgb(avg_bayer, cfa, black_4)
    hh, hw, _ = rgb.shape

    if grid_box is not None:
        x0, y0, x1, y1 = [float(v) * 0.5 for v in grid_box]
        corners = np.array([[x0, y0], [x1, y0], [x0, y1], [x1, y1]], dtype=np.float64)
    else:
        # Auto-detect 4 bright corner fiducial squares placed outside the 6x4 chart!
        lum = 0.25 * rgb[:, :, 0] + 0.5 * rgb[:, :, 1] + 0.25 * rgb[:, :, 2]
        pad_l = np.pad(lum, 1, mode="edge")
        lum_s = (
            pad_l[0:-2, 0:-2] + pad_l[0:-2, 1:-1] + pad_l[0:-2, 2:]
            + pad_l[1:-1, 0:-2] + pad_l[1:-1, 1:-1] + pad_l[1:-1, 2:]
            + pad_l[2:, 0:-2] + pad_l[2:, 1:-1] + pad_l[2:, 2:]
        ) / 9.0
        bg = float(np.percentile(lum_s, 20.0))
        hi_t = bg + (float(np.percentile(lum_s, 99.3)) - bg) * 0.62
        mask = lum_s >= hi_t
        yy, xx = np.nonzero(mask)
        if len(xx) < 16:
            raise ValueError("Could not detect bright fiducial corners; pass --grid-box x0,y0,x1,y1")
        cx, cy = 0.5 * (xx.min() + xx.max()), 0.5 * (yy.min() + yy.max())
        span_min = max(12.0, float(min(xx.max() - xx.min(), yy.max() - yy.min())))
        r_win = max(2.8, 0.055 * span_min)
        quads = [
            (xx < cx) & (yy < cy),
            (xx >= cx) & (yy < cy),
            (xx < cx) & (yy >= cy),
            (xx >= cx) & (yy >= cy),
        ]
        corners = []
        for qm in quads:
            if int(qm.sum()) < 3:
                raise ValueError("Incomplete 4-corner fiducials in FOV; pass --grid-box x0,y0,x1,y1")
            qx = xx[qm].astype(np.float64)
            qy = yy[qm].astype(np.float64)
            qw = np.maximum(1e-3, lum_s[yy[qm], xx[qm]] - bg)
            dist = np.abs(qx - cx) + 1.15 * np.abs(qy - cy)
            ext_idx = int(np.argmax(dist))
            sx, sy = float(qx[ext_idx]), float(qy[ext_idx])
            for _ in range(3):
                near = (np.abs(qx - sx) <= r_win) & (np.abs(qy - sy) <= r_win)
                if not np.any(near):
                    break
                w_sum = float(np.sum(qw[near]))
                sx = float(np.sum(qx[near] * qw[near]) / w_sum)
                sy = float(np.sum(qy[near] * qw[near]) / w_sum)
            corners.append([sx, sy])
        corners = np.array(corners, dtype=np.float64)  # TL, TR, BL, BR in half-res coords

    # In our fiducial chart template, fiducial centers sit at normalized (-0.08, -0.10) .. (1.08, 1.10)
    # around the 6x4 patch grid [0..1] x [0..1] (or [0..1] directly when --grid-box is given).
    u_min, u_max = (0.0, 1.0) if grid_box is not None else (-0.08, 1.08)
    v_min, v_max = (0.0, 1.0) if grid_box is not None else (-0.10, 1.10)

    def map_uv(u, v):
        fu = (u - u_min) / (u_max - u_min)
        fv = (v - v_min) / (v_max - v_min)
        top = (1.0 - fu) * corners[0] + fu * corners[1]
        bot = (1.0 - fu) * corners[2] + fu * corners[3]
        return (1.0 - fv) * top + fv * bot

    patches = []
    for r in range(4):
        for c in range(6):
            uc = (c + 0.5) / 6.0
            vc = (r + 0.5) / 4.0
            samples = []
            for du in (-0.035, 0.0, 0.035):
                for dv in (-0.045, 0.0, 0.045):
                    px, py = map_uv(uc + du, vc + dv)
                    ix = min(hw - 2, max(1, int(round(px))))
                    iy = min(hh - 2, max(1, int(round(py))))
                    samples.append(np.median(rgb[iy - 1:iy + 2, ix - 1:ix + 2].reshape(-1, 3), axis=0))
            patches.append(np.mean(samples, axis=0))
    return np.array(patches, dtype=np.float64), (corners * 2.0).tolist()


def _xyz_d50_to_lab(xyz):
    import numpy as np
    xr = xyz[:, 0] / D50_XYZ[0]
    yr = xyz[:, 1] / D50_XYZ[1]
    zr = xyz[:, 2] / D50_XYZ[2]
    eps = 216.0 / 24389.0
    kap = 24389.0 / 27.0
    fx = np.where(xr > eps, np.cbrt(np.maximum(xr, 0.0)), (kap * xr + 16.0) / 116.0)
    fy = np.where(yr > eps, np.cbrt(np.maximum(yr, 0.0)), (kap * yr + 16.0) / 116.0)
    fz = np.where(zr > eps, np.cbrt(np.maximum(zr, 0.0)), (kap * zr + 16.0) / 116.0)
    L = 116.0 * fy - 16.0
    a = 500.0 * (fx - fy)
    b = 200.0 * (fy - fz)
    return np.stack([L, a, b], axis=-1)


def fit_dng_forward_and_color_matrix(cam_24, ref_xyz_d50=None, reg_lambda: float = 1e-2):
    """Fit white-preserving DNG ForwardMatrix (Cam_WB -> XYZ_D50) and ColorMatrix (XYZ_D50 -> Cam_Raw)."""
    import numpy as np
    if ref_xyz_d50 is None:
        ref_xyz_d50 = np.array(COLORCHECKER_24_XYZ_D50, dtype=np.float64)
    cam = np.maximum(1e-6, np.array(cam_24, dtype=np.float64))

    # Estimate camera neutral from achromatic patches #19..#22 (indices 18..21)
    neut_patches = cam[18:22]
    neut_ratios = neut_patches / np.maximum(1e-6, neut_patches[:, 1:2])
    cam_neutral = np.median(neut_ratios, axis=0)  # [R_n/G_n, 1.0, B_n/G_n]

    # White-balance camera patches and normalize exposure gain on grey patches #19..#22
    cam_wb = cam / cam_neutral[None, :]
    gain_scale = float(np.sum(ref_xyz_d50[18:22, 1] * cam_wb[18:22, 1]) / max(1e-9, np.sum(cam_wb[18:22, 1] ** 2)))
    C = cam_wb * gain_scale

    # Prior: sRGB-D50 linear RGB -> XYZ_D50 matrix (rows sum to D50_XYZ)
    fm_prior = np.array([
        [0.4360747, 0.3850649, 0.1430804],
        [0.2225045, 0.7168786, 0.0606169],
        [0.0139322, 0.0971045, 0.7141733],
    ], dtype=np.float64)

    # Weight chromatic + neutral patches; solve equality-constrained ridge regression per row:
    #   min ||C w - y||^2 + reg * ||w - w0||^2   s.t.   1^T w = D50_XYZ[k]
    Fm = np.zeros((3, 3), dtype=np.float64)
    ctc = C.T @ C + reg_lambda * np.eye(3)
    ones = np.ones((3, 1), dtype=np.float64)
    kkt = np.block([[2.0 * ctc, ones], [ones.T, np.zeros((1, 1))]])
    for k in range(3):
        rhs_top = 2.0 * (C.T @ ref_xyz_d50[:, k] + reg_lambda * fm_prior[k])
        sol = np.linalg.solve(kkt, np.append(rhs_top, D50_XYZ[k]))
        Fm[k, :] = sol[:3]

    # Corresponding ColorMatrix: maps XYZ_D50 -> un-white-balanced Camera RGB (scaled so green row norm ~ 1)
    Cm = np.diag(cam_neutral) @ np.linalg.inv(Fm)
    Cm = Cm / max(1e-6, abs(float(Cm[1, 1])))

    pred_xyz_before = np.maximum(1e-6, C @ fm_prior.T)
    pred_xyz_after = np.maximum(1e-6, C @ Fm.T)
    lab_ref = _xyz_d50_to_lab(ref_xyz_d50)
    de_before = np.linalg.norm(_xyz_d50_to_lab(pred_xyz_before) - lab_ref, axis=-1)
    de_after = np.linalg.norm(_xyz_d50_to_lab(pred_xyz_after) - lab_ref, axis=-1)

    return {
        "as_shot_neutral": [round(float(x), 6) for x in cam_neutral],
        "forward_matrix": [round(float(x), 6) for x in Fm.reshape(-1)],
        "color_matrix": [round(float(x), 6) for x in Cm.reshape(-1)],
        "mean_delta_e_ab_uncalibrated": round(float(np.mean(de_before)), 3),
        "mean_delta_e_ab_calibrated": round(float(np.mean(de_after)), 3),
        "max_delta_e_ab_calibrated": round(float(np.max(de_after)), 3),
    }


def cmd_color_chart(args):
    import numpy as np
    from gpr_cam import find_binary
    decoder = find_binary("stock_video", args.decoder_bin)
    black_4 = [float(x) for x in args.black_level.split(",")] if "," in str(args.black_level) else [float(args.black_level)] * 4
    box = [float(x) for x in args.grid_box.split(",")] if args.grid_box else None

    cfa_d65, _, _, _ = _read_clip_cfa_and_bits(args.d65_clip)
    d65_frames = extract_dng_frames(args.d65_clip, decoder)
    d65_avg = np.mean(np.stack(d65_frames, axis=0), axis=0)
    d65_patches, d65_corners = extract_colorchecker_24_patches(d65_avg, cfa_d65, black_4, box)
    d65_fit = fit_dng_forward_and_color_matrix(d65_patches)

    if args.tungsten_clip:
        cfa_a, _, _, _ = _read_clip_cfa_and_bits(args.tungsten_clip)
        a_frames = extract_dng_frames(args.tungsten_clip, decoder)
        a_avg = np.mean(np.stack(a_frames, axis=0), axis=0)
        a_patches, _ = extract_colorchecker_24_patches(a_avg, cfa_a, black_4, box)
        a_fit = fit_dng_forward_and_color_matrix(a_patches)
        dual = True
    else:
        a_fit = None
        dual = False

    if dual:
        ill1, ill2 = 17, 21  # StdA (2856K), D65 (6504K)
        cm1, cm2 = a_fit["color_matrix"], d65_fit["color_matrix"]
        fm1, fm2 = a_fit["forward_matrix"], d65_fit["forward_matrix"]
        tags = [
            raw_media.record(50778, 3, 1, struct.pack("<H", ill1)),
            raw_media.record(50779, 3, 1, struct.pack("<H", ill2)),
            raw_media.record(50721, 10, 9, _pack_srational_array(cm1)),
            raw_media.record(50722, 10, 9, _pack_srational_array(cm2)),
            raw_media.record(50964, 10, 9, _pack_srational_array(fm1)),
            raw_media.record(50965, 10, 9, _pack_srational_array(fm2)),
        ]
    else:
        ill1, ill2 = 21, None
        cm1, cm2 = d65_fit["color_matrix"], None
        fm1, fm2 = d65_fit["forward_matrix"], None
        tags = [
            raw_media.record(50778, 3, 1, struct.pack("<H", 21)),
            raw_media.record(50721, 10, 9, _pack_srational_array(cm1)),
            raw_media.record(50964, 10, 9, _pack_srational_array(fm1)),
        ]

    report = {
        "schema": "gpr.color_calibration.v1",
        "dual_illuminant": dual,
        "calibration_illuminant_1": ill1,
        "calibration_illuminant_2": ill2,
        "color_matrix_1": cm1,
        "color_matrix_2": cm2,
        "forward_matrix_1": fm1,
        "forward_matrix_2": fm2,
        "d65_fit": d65_fit,
        "tungsten_stdA_fit": a_fit,
        "detected_fiducial_corners_px": d65_corners,
        "dng_color_tags": tags,
    }

    if args.base_metadata:
        meta = json.loads(args.base_metadata.read_text())
        replace_codes = {50721, 50722, 50778, 50779, 50964, 50965}
        meta["image"] = [t for t in meta["image"] if t["code"] not in replace_codes] + tags
        raw_media.validate(meta)
        out_obj = meta
    else:
        out_obj = report

    text = json.dumps(out_obj, indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    print(text, end="")


# ---- 4. Optical Distortion & Lateral Chromatic Aberration (OpcodeList3 WarpRectilinear Tag 51022) ----

def pack_dng_warp_rectilinear(planes_kr, cx: float = 0.5, cy: float = 0.5) -> bytes:
    """Pack 1-plane or 3-plane (R,G,B) radial warp + lateral CA into DNG 1.4 OpcodeList3 (Opcode 1)."""
    if len(planes_kr) not in (1, 3):
        raise ValueError("WarpRectilinear requires 1 or 3 plane parameter tuples")
    coeffs = bytearray(struct.pack(">I", len(planes_kr)))
    for kr0, kr1, kr2, kr3 in planes_kr:
        coeffs.extend(struct.pack(">6d", float(kr0), float(kr1), float(kr2), float(kr3), 0.0, 0.0))
    coeffs.extend(struct.pack(">2d", float(cx), float(cy)))
    return struct.pack(">I", 1) + struct.pack(">4I", 1, 0x01040000, 1, len(coeffs)) + bytes(coeffs)


def analyze_checkerboard_geometry(avg_bayer, cfa: str, black_4=None):
    """Estimate R/B lateral chromatic aberration magnification & radial k1 on a checkerboard frame."""
    import numpy as np
    if black_4 is None:
        black_4 = [256.0, 256.0, 256.0, 256.0]
    rgb = _bayer_to_half_rgb(avg_bayer, cfa, black_4)
    hh, hw, _ = rgb.shape
    cx, cy = (hw - 1) * 0.5, (hh - 1) * 0.5
    r_max = math.hypot(cx, cy)

    # Smooth 3x3 box filter on R, G, B to suppress shot noise before sub-pixel saddle detection
    def smooth3(img):
        p = np.pad(img, 1, mode="edge")
        return (p[:-2, :-2] + p[:-2, 1:-1] + p[:-2, 2:] +
                p[1:-1, :-2] + p[1:-1, 1:-1] + p[1:-1, 2:] +
                p[2:, :-2] + p[2:, 1:-1] + p[2:, 2:]) / 9.0

    rs, gs, bs = smooth3(rgb[:, :, 0]), smooth3(rgb[:, :, 1]), smooth3(rgb[:, :, 2])

    def saddle_field(ch):
        ixx = ch[1:-1, 2:] - 2.0 * ch[1:-1, 1:-1] + ch[1:-1, :-2]
        iyy = ch[2:, 1:-1] - 2.0 * ch[1:-1, 1:-1] + ch[:-2, 1:-1]
        ixy = 0.25 * (ch[2:, 2:] - ch[2:, :-2] - ch[:-2, 2:] + ch[:-2, :-2])
        out = np.zeros_like(ch)
        # Checkerboard corner has strong negative Hessian determinant: -(Ixx*Iyy - Ixy^2) > 0
        out[1:-1, 1:-1] = np.maximum(0.0, -(ixx * iyy - ixy * ixy))
        return out

    sg = saddle_field(gs)
    sr = saddle_field(rs)
    sb = saddle_field(bs)

    # Local 9x9 non-maximum suppression on Green saddle response
    margin = 16
    thresh = max(1e-3, float(np.percentile(sg[margin:-margin, margin:-margin], 99.2)) * 0.35)
    pts_g, pts_r, pts_b = [], [], []

    def subpixel_centroid(field, iy, ix, rad=3):
        patch = field[iy - rad:iy + rad + 1, ix - rad:ix + rad + 1]
        tot = float(np.sum(patch))
        if tot <= 1e-9:
            return None
        wy, wx = np.mgrid[-rad:rad + 1, -rad:rad + 1]
        return (ix + float(np.sum(patch * wx)) / tot, iy + float(np.sum(patch * wy)) / tot)

    for iy in range(margin, hh - margin, 3):
        row_slice = sg[iy, margin:hw - margin]
        if float(np.max(row_slice)) < thresh:
            continue
        for ix in range(margin, hw - margin):
            val = sg[iy, ix]
            if val < thresh:
                continue
            if val < float(np.max(sg[iy - 5:iy + 6, ix - 5:ix + 6])):
                continue
            cg = subpixel_centroid(sg, iy, ix, 3)
            cr = subpixel_centroid(sr, iy, ix, 4)
            cb = subpixel_centroid(sb, iy, ix, 4)
            if cg and cr and cb:
                if math.hypot(cr[0] - cg[0], cr[1] - cg[1]) < 2.5 and math.hypot(cb[0] - cg[0], cb[1] - cg[1]) < 2.5:
                    pts_g.append(cg)
                    pts_r.append(cr)
                    pts_b.append(cb)

    if len(pts_g) < 8:
        # Neutral identity fallback if insufficient corners in frame
        scale_r, scale_b, dk1_r, dk1_b = 1.0, 1.0, 0.0, 0.0
    else:
        pg = np.array(pts_g, dtype=np.float64) - np.array([[cx, cy]])
        pr = np.array(pts_r, dtype=np.float64) - np.array([[cx, cy]])
        pb = np.array(pts_b, dtype=np.float64) - np.array([[cx, cy]])
        rg = np.hypot(pg[:, 0], pg[:, 1])
        valid = rg > (0.15 * r_max)
        if int(np.sum(valid)) >= 6:
            rg_v = rg[valid]
            rn2 = (rg_v / r_max) ** 2
            ratio_r = np.hypot(pr[valid, 0], pr[valid, 1]) / rg_v
            ratio_b = np.hypot(pb[valid, 0], pb[valid, 1]) / rg_v
            # Robust Huber/median-clipped linear fit in r^2: ratio(r) = kr0 + kr1 * r_norm^2
            med_r, med_b = float(np.median(ratio_r)), float(np.median(ratio_b))
            in_r = np.abs(ratio_r - med_r) < 0.015
            in_b = np.abs(ratio_b - med_b) < 0.015
            if int(np.sum(in_r)) >= 4:
                c_r = np.polyfit(rn2[in_r], ratio_r[in_r], 1)
                dk1_r, scale_r = float(np.clip(c_r[0], -0.05, 0.05)), float(np.clip(c_r[1], 0.990, 1.010))
            else:
                scale_r, dk1_r = float(np.clip(med_r, 0.990, 1.010)), 0.0
            if int(np.sum(in_b)) >= 4:
                c_b = np.polyfit(rn2[in_b], ratio_b[in_b], 1)
                dk1_b, scale_b = float(np.clip(c_b[0], -0.05, 0.05)), float(np.clip(c_b[1], 0.990, 1.010))
            else:
                scale_b, dk1_b = float(np.clip(med_b, 0.990, 1.010)), 0.0
        else:
            scale_r, scale_b, dk1_r, dk1_b = 1.0, 1.0, 0.0, 0.0

    planes_kr = [
        (round(scale_r, 7), round(dk1_r, 7), 0.0, 0.0),
        (1.0,               0.0,             0.0, 0.0),
        (round(scale_b, 7), round(dk1_b, 7), 0.0, 0.0),
    ]
    op_bytes = pack_dng_warp_rectilinear(planes_kr, 0.5, 0.5)
    corner_ca_r_px = abs((scale_r + dk1_r - 1.0) * r_max * 2.0)
    corner_ca_b_px = abs((scale_b + dk1_b - 1.0) * r_max * 2.0)
    return {
        "schema": "gpr.lens_geometry.v1",
        "width": int(avg_bayer.shape[1]),
        "height": int(avg_bayer.shape[0]),
        "corners_detected": len(pts_g),
        "red_radial_scale_kr0": round(scale_r, 7),
        "red_radial_k1": round(dk1_r, 7),
        "blue_radial_scale_kr0": round(scale_b, 7),
        "blue_radial_k1": round(dk1_b, 7),
        "corner_lateral_ca_red_px": round(corner_ca_r_px, 3),
        "corner_lateral_ca_blue_px": round(corner_ca_b_px, 3),
        "planes_kr": [list(t) for t in planes_kr],
        "dng_tag_51022": raw_media.record(51022, 7, len(op_bytes), op_bytes),
    }


def cmd_lens_geometry(args):
    import numpy as np
    from gpr_cam import find_binary
    decoder = find_binary("stock_video", args.decoder_bin)
    cfa, _, _, _ = _read_clip_cfa_and_bits(args.clip)
    frames = extract_dng_frames(args.clip, decoder)
    avg = np.mean(np.stack(frames, axis=0), axis=0)
    black_4 = [float(x) for x in args.black_level.split(",")] if "," in str(args.black_level) else [float(args.black_level)] * 4
    report = analyze_checkerboard_geometry(avg, cfa, black_4)

    if args.base_metadata:
        meta = json.loads(args.base_metadata.read_text())
        meta["image"] = [t for t in meta["image"] if t["code"] != 51022] + [report["dng_tag_51022"]]
        raw_media.validate(meta)
        out_obj = meta
    else:
        out_obj = report

    text = json.dumps(out_obj, indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    print(text, end="")


# ---- 5. Spatially-Varying 9-Zone PSF / MTF50 Aperture Calibration (gpr.psf_profile.v1) ----

def _kernel_optical_metrics(kernel, pixel_scale: float = 2.0):
    """Compute FWHM (sensor pixels), astigmatism ratio, and 2D FFT MTF50 (cy/px) for a 2D PSF kernel."""
    import numpy as np
    k = np.maximum(0.0, np.asarray(kernel, dtype=np.float64))
    tot = float(k.sum())
    if tot <= 1e-12:
        return {"fwhm_px": 0.0, "mtf50_cy_px": 0.5, "astigmatism_ratio": 1.0}
    k = k / tot
    ks = k.shape[0]
    rad = ks // 2
    yy, xx = np.mgrid[-rad:rad + 1, -rad:rad + 1].astype(np.float64)
    mx = float(np.sum(k * xx))
    my = float(np.sum(k * yy))
    var_x = max(1e-4, float(np.sum(k * ((xx - mx) ** 2))))
    var_y = max(1e-4, float(np.sum(k * ((yy - my) ** 2))))
    sig_x = math.sqrt(var_x)
    sig_y = math.sqrt(var_y)
    fwhm_px = 2.35482 * math.sqrt(0.5 * (var_x + var_y)) * pixel_scale
    astig = max(sig_x, sig_y) / max(1e-4, min(sig_x, sig_y))

    # 2D FFT Optical Transfer Function (MTF = |OTF|) zero-padded to 64x64
    n_fft = 64
    pad = np.zeros((n_fft, n_fft), dtype=np.float64)
    pad[:ks, :ks] = k
    otf = np.abs(np.fft.fft2(pad))
    otf /= max(1e-12, float(otf[0, 0]))
    fy = np.fft.fftfreq(n_fft)[:, None]
    fx = np.fft.fftfreq(n_fft)[None, :]
    fr = np.hypot(fx, fy)
    # Sample radial MTF curve in 32 bins from 0..0.5 cy/half-px -> divide by pixel_scale for cy/sensor-px
    freqs = np.linspace(0.0, 0.5, 40)
    mtf50_half = 0.5
    prev_f, prev_m = 0.0, 1.0
    for f_cur in freqs[1:]:
        ring = (fr >= f_cur - 0.015) & (fr < f_cur + 0.015)
        if not np.any(ring):
            continue
        m_cur = float(np.mean(otf[ring]))
        if m_cur <= 0.5:
            frac = (prev_m - 0.5) / max(1e-6, prev_m - m_cur)
            mtf50_half = prev_f + frac * (f_cur - prev_f)
            break
        prev_f, prev_m = f_cur, m_cur
    return {
        "fwhm_px": round(fwhm_px, 3),
        "mtf50_cy_px": round(mtf50_half / max(1.0, pixel_scale), 4),
        "astigmatism_ratio": round(astig, 3),
    }


def _shift_patch_bilinear(patch, dx: float, dy: float):
    import numpy as np
    h, w = patch.shape
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    sx = np.clip(xx + dx, 0.0, w - 1.0001)
    sy = np.clip(yy + dy, 0.0, h - 1.0001)
    x0 = np.floor(sx).astype(np.int32)
    y0 = np.floor(sy).astype(np.int32)
    fx = sx - x0
    fy = sy - y0
    top = patch[y0, x0] * (1.0 - fx) + patch[y0, x0 + 1] * fx
    bot = patch[y0 + 1, x0] * (1.0 - fx) + patch[y0 + 1, x0 + 1] * fx
    return top * (1.0 - fy) + bot * fy


def analyze_psf_starfield(avg_bayer, cfa: str, black_4=None, aperture_fstop: float = 1.4,
                          kernel_size: int = 7, grid_rows: int = 3, grid_cols: int = 3):
    """Estimate spatially-varying 3x3 zone 2D PSF kernels & MTF50 from an isolated pinhole/dot-grid frame."""
    import numpy as np
    if kernel_size not in (5, 7):
        raise ValueError("kernel_size must be 5 or 7")
    if black_4 is None:
        black_4 = [256.0, 256.0, 256.0, 256.0]
    rgb = _bayer_to_half_rgb(avg_bayer, cfa, black_4)
    hh, hw, _ = rgb.shape
    lum = 0.25 * rgb[:, :, 0] + 0.5 * rgb[:, :, 1] + 0.25 * rgb[:, :, 2]
    bg = float(np.percentile(lum, 20.0))
    sig = np.maximum(0.0, lum - bg)

    rad = kernel_size // 2
    margin = rad + 3
    peak_max = float(np.max(sig[margin:-margin, margin:-margin])) if (hh > 2 * margin and hw > 2 * margin) else 0.0
    thresh = max(12.0, peak_max * 0.22)

    zone_patches = [[[] for _ in range(grid_cols)] for _ in range(grid_rows)]
    all_patches = []
    rgb_patches = [[], [], []]
    yy_k, xx_k = np.mgrid[-rad:rad + 1, -rad:rad + 1].astype(np.float64)

    for iy in range(margin, hh - margin):
        if float(np.max(sig[iy, margin:hw - margin])) < thresh:
            continue
        for ix in range(margin, hw - margin):
            v = sig[iy, ix]
            if v < thresh:
                continue
            if v < float(np.max(sig[iy - 4:iy + 5, ix - 4:ix + 5])):
                continue
            ring_blk = sig[iy - rad - 1:iy + rad + 2, ix - rad - 1:ix + rad + 2]
            perim = np.concatenate([ring_blk[0, :], ring_blk[-1, :], ring_blk[1:-1, 0], ring_blk[1:-1, -1]])
            loc_bg = float(np.median(perim))
            p_raw = np.maximum(0.0, sig[iy - rad:iy + rad + 1, ix - rad:ix + rad + 1] - loc_bg)
            tot = float(p_raw.sum())
            if tot <= 1e-6:
                continue
            dx = float(np.sum(p_raw * xx_k) / tot)
            dy = float(np.sum(p_raw * yy_k) / tot)
            if abs(dx) > 1.5 or abs(dy) > 1.5:
                continue
            p_cent = _shift_patch_bilinear(p_raw, dx, dy)
            p_sum = float(p_cent.sum())
            if p_sum <= 1e-6:
                continue
            p_norm = p_cent / p_sum
            zr = min(grid_rows - 1, max(0, int(grid_rows * iy / max(1, hh))))
            zc = min(grid_cols - 1, max(0, int(grid_cols * ix / max(1, hw))))
            zone_patches[zr][zc].append(p_norm)
            all_patches.append(p_norm)
            for ch in range(3):
                c_blk = rgb[iy - rad - 1:iy + rad + 2, ix - rad - 1:ix + rad + 2, ch]
                c_perim = np.concatenate([c_blk[0, :], c_blk[-1, :], c_blk[1:-1, 0], c_blk[1:-1, -1]])
                c_p = np.maximum(0.0, rgb[iy - rad:iy + rad + 1, ix - rad:ix + rad + 1, ch] - float(np.median(c_perim)))
                cs = float(c_p.sum())
                if cs > 1e-6:
                    rgb_patches[ch].append(_shift_patch_bilinear(c_p, dx, dy) / cs)

    if not all_patches:
        delta = np.zeros((kernel_size, kernel_size), dtype=np.float64)
        delta[rad, rad] = 1.0
        global_k = delta
    else:
        global_k = np.median(np.stack(all_patches, axis=0), axis=0)
        global_k = global_k / max(1e-12, float(global_k.sum()))

    zone_kernels = []
    zone_metrics = []
    for zr in range(grid_rows):
        row_k = []
        for zc in range(grid_cols):
            plist = zone_patches[zr][zc]
            if plist:
                zk = np.median(np.stack(plist, axis=0), axis=0)
                zk = zk / max(1e-12, float(zk.sum()))
            else:
                zk = global_k.copy()
            row_k.append([[round(float(zk[r, c]), 6) for c in range(kernel_size)] for r in range(kernel_size)])
            met = _kernel_optical_metrics(zk, pixel_scale=2.0)
            met["zone"] = [zr, zc]
            met["dots"] = len(plist)
            zone_metrics.append(met)
        zone_kernels.append(row_k)

    rgb_fwhm = []
    for ch in range(3):
        if rgb_patches[ch]:
            ck = np.median(np.stack(rgb_patches[ch], axis=0), axis=0)
            rgb_fwhm.append(_kernel_optical_metrics(ck, pixel_scale=2.0)["fwhm_px"])
        else:
            rgb_fwhm.append(_kernel_optical_metrics(global_k, pixel_scale=2.0)["fwhm_px"])

    ctr_met = zone_metrics[4] if len(zone_metrics) == 9 else zone_metrics[0]
    corner_ids = [0, 2, 6, 8] if len(zone_metrics) == 9 else [0]
    corner_fwhm = round(float(np.mean([zone_metrics[i]["fwhm_px"] for i in corner_ids])), 3)
    corner_mtf50 = round(float(np.mean([zone_metrics[i]["mtf50_cy_px"] for i in corner_ids])), 4)

    return {
        "schema": "gpr.psf_profile.v1",
        "width": int(avg_bayer.shape[1]),
        "height": int(avg_bayer.shape[0]),
        "aperture_fstop": round(float(aperture_fstop), 2),
        "kernel_size": kernel_size,
        "grid_rows": grid_rows,
        "grid_cols": grid_cols,
        "dots_detected": len(all_patches),
        "center_fwhm_px": ctr_met["fwhm_px"],
        "corner_fwhm_px": corner_fwhm,
        "center_mtf50_cy_px": ctr_met["mtf50_cy_px"],
        "corner_mtf50_cy_px": corner_mtf50,
        "rgb_fwhm_px": rgb_fwhm,
        "zone_kernels": zone_kernels,
        "zone_metrics": zone_metrics,
    }


def cmd_psf(args):
    import numpy as np
    from gpr_cam import find_binary
    decoder = find_binary("stock_video", args.decoder_bin)
    cfa, _, _, _ = _read_clip_cfa_and_bits(args.clip)
    frames = extract_dng_frames(args.clip, decoder)
    avg = np.mean(np.stack(frames, axis=0), axis=0)
    black_4 = [float(x) for x in args.black_level.split(",")] if "," in str(args.black_level) else [float(args.black_level)] * 4
    report = analyze_psf_starfield(
        avg, cfa, black_4=black_4, aperture_fstop=args.aperture, kernel_size=args.kernel_size,
    )
    text = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    print(text, end="")


# ---- 6. Unified Camera Profile Compiler (gpr.camera_profile.v1) ----

def compile_camera_profile(name: str, dark: dict = None, flat: dict = None,
                           color: dict = None, geom: dict = None, noise: dict = None,
                           psf: dict = None) -> dict:
    prof = {
        "schema": PROFILE_SCHEMA,
        "profile_name": name,
        "extra_dng_tags": [],
    }
    if dark:
        prof["black_level_4"] = dark["black_level_4"]
        prof["dark_read_sigma_adu"] = dark.get("read_sigma_adu")
        prof["defect_count"] = dark.get("defect_count", 0)
        if dark.get("defect_count", 0) > 0 and dark.get("dng_tag_51008"):
            prof["extra_dng_tags"].append(dark["dng_tag_51008"])
    if flat and flat.get("dng_tag_51009"):
        prof["gain_map_grid"] = [flat.get("grid_rows"), flat.get("grid_cols")]
        prof["extra_dng_tags"].append(flat["dng_tag_51009"])
    if color:
        prof["dual_illuminant"] = bool(color.get("dual_illuminant"))
        prof["calibration_illuminant_1"] = color.get("calibration_illuminant_1", 21)
        prof["calibration_illuminant_2"] = color.get("calibration_illuminant_2")
        prof["color_matrix_1"] = color.get("color_matrix_1")
        prof["color_matrix_2"] = color.get("color_matrix_2")
        prof["forward_matrix_1"] = color.get("forward_matrix_1")
        prof["forward_matrix_2"] = color.get("forward_matrix_2")
        for t in color.get("dng_color_tags", []):
            prof["extra_dng_tags"].append(t)
    if geom and geom.get("dng_tag_51022"):
        prof["corner_lateral_ca_px"] = [
            geom.get("corner_lateral_ca_red_px", 0.0),
            geom.get("corner_lateral_ca_blue_px", 0.0),
        ]
        prof["extra_dng_tags"].append(geom["dng_tag_51022"])
    if noise:
        prof["noise_profile"] = noise
    if psf:
        prof["psf_profile"] = psf
    return prof


def apply_camera_profile_to_metadata(meta: dict, profile: dict) -> dict:
    out = dict(meta)
    tags = list(out.get("image", []))
    replace_codes = {t["code"] for t in profile.get("extra_dng_tags", [])}
    extra = list(profile.get("extra_dng_tags", []))
    if profile.get("black_level_4"):
        replace_codes.add(50714)
        extra.append(raw_media.record(50714, 5, 4, _pack_urational_array(profile["black_level_4"], 100)))
    out["image"] = [t for t in tags if t["code"] not in replace_codes] + extra
    raw_media.validate(out)
    return out


def cmd_compile_profile(args):
    dark = json.loads(args.dark.read_text()) if args.dark else None
    flat = json.loads(args.flat_field.read_text()) if args.flat_field else None
    color = json.loads(args.color.read_text()) if args.color else None
    geom = json.loads(args.geometry.read_text()) if args.geometry else None
    noise = json.loads(args.noise.read_text()) if args.noise else None
    psf = json.loads(args.psf.read_text()) if getattr(args, "psf", None) else None
    prof = compile_camera_profile(args.name, dark=dark, flat=flat, color=color, geom=geom, noise=noise, psf=psf)

    if args.base_metadata:
        base = json.loads(args.base_metadata.read_text())
        out_obj = apply_camera_profile_to_metadata(base, prof)
    else:
        out_obj = prof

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
    ff.add_argument("--flat-mode", choices=("radial", "raw"), default="radial",
                    help="Symmetric tilt-immune optical fit ('radial', default) or direct integrating-sphere grid ('raw')")
    ff.add_argument("--base-metadata", type=Path, help="Optional gpr.raw_metadata.v1 JSON to inject tag 51009 into")
    ff.add_argument("--decoder-bin", type=Path)
    ff.add_argument("--output", type=Path)

    dk = sub.add_parser("dark-frame", help="Calibrate 4-phase BlackLevel & DNG OpcodeList1 static defect map")
    dk.add_argument("clip", type=Path, help="Base-ISO cap-on / dark-room BL01 .gvid clip")
    dk.add_argument("--high-gain-clip", type=Path, help="Optional high-ISO dark BL01 clip to catch warm pixels")
    dk.add_argument("--sigma-mult", type=float, default=8.0)
    dk.add_argument("--min-excess-adu", type=float, default=12.0)
    dk.add_argument("--base-metadata", type=Path)
    dk.add_argument("--decoder-bin", type=Path)
    dk.add_argument("--output", type=Path)

    cc = sub.add_parser("color-chart", help="Fit Single/Dual-Illuminant ColorMatrix1/2 & ForwardMatrix1/2")
    cc.add_argument("--d65-clip", type=Path, required=True, help="24-patch ColorChecker BL01 clip under D65 (~6500K)")
    cc.add_argument("--tungsten-clip", type=Path, help="Optional 24-patch ColorChecker BL01 clip under StdA (~2856K)")
    cc.add_argument("--black-level", default="256.0", help="Scalar or 4 comma-separated CFA black levels")
    cc.add_argument("--grid-box", help="Optional x0,y0,x1,y1 pixel bounding box of 6x4 patch grid")
    cc.add_argument("--base-metadata", type=Path)
    cc.add_argument("--decoder-bin", type=Path)
    cc.add_argument("--output", type=Path)

    lg = sub.add_parser("lens-geometry", help="Measure lateral chromatic aberration into DNG OpcodeList3 WarpRectilinear")
    lg.add_argument("clip", type=Path, help="Checkerboard BL01 .gvid clip")
    lg.add_argument("--black-level", default="256.0")
    lg.add_argument("--base-metadata", type=Path)
    lg.add_argument("--decoder-bin", type=Path)
    lg.add_argument("--output", type=Path)

    ps = sub.add_parser("psf", help="Measure spatially-varying 3x3 zone 2D PSF & MTF50 from a pinhole/dot-grid clip")
    ps.add_argument("clip", type=Path, help="Isolated pinhole/dot-grid BL01 .gvid clip")
    ps.add_argument("--black-level", default="256.0")
    ps.add_argument("--aperture", type=float, default=1.4, help="Lens aperture f-number (e.g. 1.4, 2.8, 5.6)")
    ps.add_argument("--kernel-size", type=int, choices=(5, 7), default=7)
    ps.add_argument("--decoder-bin", type=Path)
    ps.add_argument("--output", type=Path)

    cp = sub.add_parser("compile-profile", help="Bundle calibration JSONs into a gpr.camera_profile.v1 file")
    cp.add_argument("--name", default="Custom Cinema Profile")
    cp.add_argument("--dark", type=Path)
    cp.add_argument("--flat-field", type=Path)
    cp.add_argument("--color", type=Path)
    cp.add_argument("--geometry", type=Path)
    cp.add_argument("--noise", type=Path)
    cp.add_argument("--psf", type=Path)
    cp.add_argument("--base-metadata", type=Path)
    cp.add_argument("--output", type=Path)

    args = p.parse_args()
    {
        "analyze": cmd_analyze,
        "imx477-profile": cmd_imx477_default,
        "flat-field": cmd_flat_field,
        "dark-frame": cmd_dark_frame,
        "color-chart": cmd_color_chart,
        "lens-geometry": cmd_lens_geometry,
        "psf": cmd_psf,
        "compile-profile": cmd_compile_profile,
    }[args.cmd](args)


if __name__ == "__main__":
    main()
