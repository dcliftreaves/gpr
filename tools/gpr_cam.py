#!/usr/bin/env python3
"""Unified camera-to-Resolve CLI for single-file, crash-proof GPR/GVID RAW video.

Subcommands:
  record   Capture a single-file .gvid clip (from libcamera or a RAW fixture)
  inspect  Inspect header, codec (vc5/an01/bl01), END3 integrity, and embedded look
  recover  Recover all verified complete frames from a truncated/power-cut .gvid
  export   Extract calibrated editable DNGs (and optional ACES 2.0 AMF sidecar)
  render   Render a calibrated ProRes 422 HQ .mov (neutral or with gpr.look.v1)
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import raw_media
import stock_look
import stock_video


def find_binary(name: str, explicit: Path = None) -> Path:
    if explicit:
        return explicit
    candidates = [
        REPO_ROOT / "build/raw-video-sdk" / name,
        REPO_ROOT / "build/raw-video-sdk/source/app/stock_video" / name,
        REPO_ROOT / "build/raw-video" / name,
        REPO_ROOT / "build/raw-video/source/app/stock_video" / name,
        REPO_ROOT / "build-pi-cam" / name,
        REPO_ROOT / "build-pi-cam/source/app/stock_video" / name,
    ]
    for c in candidates:
        if c.is_file() and os.access(c, os.X_OK):
            return c
    which = shutil.which(name)
    if which:
        return Path(which)
    raise FileNotFoundError(f"Could not locate executable '{name}'; build with cmake --preset raw-video-sdk or pass its path.")


def run(cmd):
    res = subprocess.run([str(x) for x in cmd], capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Command failed ({res.returncode}): {' '.join(map(str, cmd))}\n{res.stderr[-2000:]}")
    return res


def cmd_record(args):
    clip_meta_tmp = None
    try:
        clip_meta_path = args.clip_metadata
        if args.look:
            look_data = stock_look.validate(json.loads(args.look.read_text()))
            base = json.loads(clip_meta_path.read_text()) if clip_meta_path else {"source_kind": "gpr_cam"}
            base["look"] = look_data
            clip_meta_tmp = tempfile.NamedTemporaryFile("w", suffix=".json", delete=False)
            json.dump(base, clip_meta_tmp)
            clip_meta_tmp.close()
            clip_meta_path = Path(clip_meta_tmp.name)

        if args.input:
            capture = find_binary("gpr_capture_app", args.capture_bin)
            cmd = [
                capture,
                "--input", args.input,
                "--output", args.output,
                "--width", args.width, "--height", args.height,
                "--cfa", args.cfa, "--sample-bits", args.sample_bits,
                "--codec", args.codec, "--quality", args.quality,
                "--frames", args.frames, "--fps-num", args.fps, "--fps-den", 1,
                "--queue", args.queue, "--workspace-mib", args.workspace_mib,
            ]
            if args.source_metadata:
                cmd += ["--source-metadata", args.source_metadata]
            if clip_meta_path:
                cmd += ["--clip-metadata", clip_meta_path]
            if args.paced:
                cmd.append("--paced")
            res = run(cmd)
            print(res.stdout, end="")
        else:
            libcam = find_binary("gpr_libcamera_app", args.libcamera_bin)
            cmd = [
                libcam,
                "--output", args.output,
                "--codec", args.codec,
                "--quality", args.quality,
                "--frames", args.frames,
                "--warmup-frames", args.warmup_frames,
                "--fps", args.fps,
                "--queue", args.queue,
            ]
            if args.width and args.height:
                cmd += ["--width", args.width, "--height", args.height]
            if args.shutter_us:
                cmd += ["--shutter-us", args.shutter_us]
            if args.gain:
                cmd += ["--gain", args.gain]
            if args.prefer_16bit:
                cmd.append("--prefer-16bit")
            if clip_meta_path:
                cmd += ["--clip-metadata", clip_meta_path]
            res = run(cmd)
            print(res.stdout, end="")
    finally:
        if clip_meta_tmp and Path(clip_meta_tmp.name).exists():
            Path(clip_meta_tmp.name).unlink()


def cmd_inspect(args):
    cmd = [sys.executable, TOOLS_DIR / "stock_video.py", "inspect", args.clip]
    if args.export_amf:
        cmd += ["--export-amf", args.export_amf]
    res = run(cmd)
    print(res.stdout, end="")


def cmd_recover(args):
    """Recover all CRC-verified complete frames from a truncated/power-cut GVID v3 into a new valid GVID v3."""
    if args.output.exists():
        raise FileExistsError(f"Output already exists: {args.output}")
    with args.input.open("rb") as f:
        header = stock_video.read_header(f)
        if header["version"] != 3:
            raise ValueError("recover requires a GVID v3 clip")
        frames = list(stock_video.records(f, header, recover=True))
    if not frames:
        raise ValueError("No complete verified frames found to recover")

    # Re-read exact raw clip header + metadata bytes to preserve codec FourCC and clip metadata verbatim
    with args.input.open("rb") as f:
        raw_hdr = f.read(64)
        raw_meta = f.read(header["_metadata_size"])

    import struct, zlib
    crc = zlib.crc32(raw_meta, zlib.crc32(raw_hdr))
    total_payload = 0
    last_ts = 0
    with args.output.open("wb") as out:
        out.write(raw_hdr)
        out.write(raw_meta)
        for idx, fr in enumerate(frames):
            fmeta = json.dumps(fr["metadata"], separators=(",", ":")).encode("utf-8") if fr["metadata"] else b""
            payload = fr["payload"]
            pcrc = zlib.crc32(payload)
            mcrc = zlib.crc32(fmeta)
            fhdr_prefix = struct.pack("<4sIQQQIII", b"FRM3", 48, idx, fr["pts_ns"],
                                      len(payload), len(fmeta), pcrc, mcrc)
            fhdr = fhdr_prefix + struct.pack("<I", zlib.crc32(fhdr_prefix))
            out.write(fhdr)
            out.write(fmeta)
            out.write(payload)
            crc = zlib.crc32(fmeta, zlib.crc32(fhdr, crc))
            crc = stock_video.crc32_combine(crc, pcrc, len(payload))
            total_payload += len(payload)
            last_ts = fr["pts_ns"]
        end_prefix = struct.pack("<4sIQQQI", b"END3", 48, len(frames), last_ts, total_payload, crc)
        end_rec = end_prefix + struct.pack("<I8s", zlib.crc32(end_prefix), bytes(8))
        out.write(end_rec)

    report = {
        "schema": "gpr.cam_recover.v1",
        "source": str(args.input),
        "output": str(args.output),
        "codec": header["codec"],
        "recovered_frames": len(frames),
        "source_was_complete": header["_complete"],
        "recovery_error": header.get("_recovery_error"),
    }
    print(json.dumps(report, indent=2))


def cmd_export(args):
    decoder = find_binary("stock_video", args.decoder_bin)
    cmd = [
        sys.executable, TOOLS_DIR / "stock_video.py", "extract", args.clip,
        "--decoder", decoder,
        "--out-dir", args.out_dir,
        "--editable", args.editable,
    ]
    if args.metadata_file:
        cmd += ["--metadata-file", args.metadata_file]
    if args.export_amf:
        cmd += ["--export-amf", args.export_amf]
    if args.recover:
        cmd.append("--recover")
    res = run(cmd)
    print(res.stdout, end="")


def cmd_render(args):
    """One-step calibrated ProRes 422 HQ render (neutral or with a gpr.look.v1 recipe)."""
    import numpy as np
    import tifffile

    if args.output.exists():
        raise FileExistsError(f"Output already exists: {args.output}")
    decoder = find_binary("stock_video", args.decoder_bin)
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg is required for ProRes rendering")

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        ext_dir = root / "dngs"
        tiff_dir = root / "tiffs"
        tiff_dir.mkdir()
        cmd = [
            sys.executable, TOOLS_DIR / "stock_video.py", "extract", args.clip,
            "--decoder", decoder, "--out-dir", ext_dir, "--editable", "dng",
        ]
        if args.metadata_file:
            cmd += ["--metadata-file", args.metadata_file]
        res = run(cmd)
        receipt = json.loads(res.stdout)
        hdr = receipt["header"]
        fps = max(1, round(hdr["fps_num"] / hdr["fps_den"]))

        # Determine look: explicit --look > embedded clip metadata look > neutral default
        if args.look:
            look = stock_look.validate(json.loads(args.look.read_text()))
        elif isinstance(hdr.get("metadata"), dict) and hdr["metadata"].get("look"):
            look = stock_look.validate(hdr["metadata"]["look"])
        else:
            look = stock_look.default_look("neutral-reference", exposure_ev=0.0)

        # DNG ColorMatrix1 maps CIE XYZ (D50 PCS) -> raw camera RGB; Bradford-adapted XYZ(D50) -> Rec.709(D65):
        d50_xyz = np.array([0.96422, 1.00000, 0.82521], dtype=np.float64)
        xyz_d50_to_rec709 = np.array([
            [ 3.1338561, -1.6168667, -0.4906146],
            [-0.9787684,  1.9161415,  0.0334540],
            [ 0.0719453, -0.2289914,  1.4052427],
        ], dtype=np.float64)

        def interp_rb(plane, cy, cx):
            h2, w2 = plane.shape
            cp = np.pad(plane, 1, mode="edge")
            dx = 1 if cx == 0 else 0
            dy = 1 if cy == 0 else 0
            out = np.empty((h2 * 2, w2 * 2), dtype=np.float32)
            out[cy::2, cx::2] = cp[1:-1, 1:-1]
            out[cy::2, 1 - cx::2] = 0.5 * (cp[1:-1, dx:dx + w2] + cp[1:-1, dx + 1:dx + 1 + w2])
            out[1 - cy::2, cx::2] = 0.5 * (cp[dy:dy + h2, 1:-1] + cp[dy + 1:dy + 1 + h2, 1:-1])
            out[1 - cy::2, 1 - cx::2] = 0.25 * (
                cp[dy:dy + h2, dx:dx + w2] + cp[dy:dy + h2, dx + 1:dx + 1 + w2] +
                cp[dy + 1:dy + 1 + h2, dx:dx + w2] + cp[dy + 1:dy + 1 + h2, dx + 1:dx + 1 + w2]
            )
            return out

        dngs = sorted(ext_dir.glob("*.dng"))
        if not dngs:
            raise RuntimeError("No editable DNGs extracted")
        for idx, dng in enumerate(dngs):
            with tifffile.TiffFile(dng) as f:
                p = f.pages[0]
                bl = p.tags[50714].value if 50714 in p.tags else 0
                black = bl[0] / bl[1] if isinstance(bl, tuple) and len(bl) == 2 else (float(bl[0]) if isinstance(bl, (tuple, list)) else float(bl))
                wl = p.tags[50717].value if 50717 in p.tags else ((1 << hdr["sample_bits"]) - 1)
                white = float(wl[0]) if isinstance(wl, (tuple, list)) else float(wl)
                if 50721 in p.tags:
                    cm_raw = p.tags[50721].value
                    cm = np.array([cm_raw[2 * i] / cm_raw[2 * i + 1] for i in range(9)], dtype=np.float64).reshape(3, 3)
                    raw_ref = np.maximum(cm @ d50_xyz, 1e-4)
                    m = xyz_d50_to_rec709 @ np.linalg.inv(cm) @ np.diag(raw_ref)
                    m = (m / m.sum(axis=1, keepdims=True)).astype(np.float32)
                else:
                    m = np.eye(3, dtype=np.float32)
                if 50728 in p.tags:
                    asn_raw = p.tags[50728].value
                    asn = np.array([asn_raw[2 * i] / asn_raw[2 * i + 1] for i in range(3)], dtype=np.float64)
                    wb = ((1.0 / asn) / (1.0 / asn[1])).astype(np.float32)
                else:
                    wb = np.ones(3, dtype=np.float32)
                bayer = p.asarray()

            x = np.clip((bayer.astype(np.float32) - black) / max(1.0, white - black), 0.0, 1.0)
            # Full-resolution CFA-aware bilinear demosaic for RGGB, BGGR, GBRG, and GRBG
            cfa = hdr["bayer"]
            pos = {ch: [] for ch in "RGB"}
            for i, ch in enumerate(cfa):
                pos[ch].append((i // 2, i % 2))
            ry, rx = pos["R"][0]
            by, bx = pos["B"][0]
            R = interp_rb(x[ry::2, rx::2], ry, rx)
            B = interp_rb(x[by::2, bx::2], by, bx)
            xp = np.pad(x, 1, mode="edge")
            g4 = 0.25 * (xp[:-2, 1:-1] + xp[2:, 1:-1] + xp[1:-1, :-2] + xp[1:-1, 2:])
            G = x.copy()
            G[ry::2, rx::2] = g4[ry::2, rx::2]
            G[by::2, bx::2] = g4[by::2, bx::2]

            rgb = np.stack([R * wb[0], G * wb[1], B * wb[2]], axis=-1)
            lin = np.clip(np.tensordot(rgb, m.T, axes=1), 0.0, 4.0)
            out16 = stock_look.apply_look_linear(lin, look, frame_index=idx)
            tifffile.imwrite(tiff_dir / f"{idx:06d}.tiff", out16)

        run([
            ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
            "-framerate", str(fps),
            "-i", str(tiff_dir / "%06d.tiff"),
            "-c:v", "prores_ks", "-profile:v", "3", "-pix_fmt", "yuv422p10le",
            "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709",
            "-movflags", "+faststart",
            args.output,
        ])

    print(json.dumps({
        "schema": "gpr.cam_render.v1",
        "clip": str(args.clip),
        "output": str(args.output),
        "codec": hdr["codec"],
        "frames": len(dngs),
        "fps": fps,
        "look_name": look["name"],
        "look_sha256": stock_look.recipe_sha256(look),
        "bytes": args.output.stat().st_size,
    }, indent=2))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    r = sub.add_parser("record", help="Record a single-file .gvid clip (libcamera or RAW fixture)")
    r.add_argument("--output", type=Path, required=True)
    r.add_argument("--codec", choices=("vc5", "an01", "bl01"), default="an01")
    r.add_argument("--quality", type=int, choices=range(6), default=3)
    r.add_argument("--frames", type=int, default=120)
    r.add_argument("--warmup-frames", type=int, default=15)
    r.add_argument("--fps", type=int, default=24)
    r.add_argument("--queue", type=int, default=8)
    r.add_argument("--width", type=int, default=0)
    r.add_argument("--height", type=int, default=0)
    r.add_argument("--shutter-us", type=int, default=0, help="Manual shutter speed in microseconds (0 = AE)")
    r.add_argument("--gain", type=float, default=0.0, help="Manual analogue gain (0 = AGC)")
    r.add_argument("--prefer-16bit", action="store_true", help="Keep 16-bit RP1 CFE words instead of native 12-bit")
    r.add_argument("--cfa", default="RGGB")
    r.add_argument("--sample-bits", type=int, choices=(12, 14, 16), default=12)
    r.add_argument("--workspace-mib", type=int, default=128)
    r.add_argument("--input", type=Path, help="Optional RAW fixture input (omit for live libcamera capture)")
    r.add_argument("--source-metadata", type=Path, help="Optional per-frame calibration JSON for fixture replay")
    r.add_argument("--clip-metadata", type=Path, help="Optional clip metadata JSON")
    r.add_argument("--look", type=Path, help="Optional gpr.look.v1 JSON to embed in clip metadata")
    r.add_argument("--paced", action="store_true")
    r.add_argument("--capture-bin", type=Path)
    r.add_argument("--libcamera-bin", type=Path)

    i = sub.add_parser("inspect", help="Inspect a .gvid clip and optionally export its ACES 2.0 AMF look")
    i.add_argument("clip", type=Path)
    i.add_argument("--export-amf", type=Path)

    rec = sub.add_parser("recover", help="Recover verified complete frames from a truncated/power-cut .gvid")
    rec.add_argument("input", type=Path)
    rec.add_argument("output", type=Path)

    e = sub.add_parser("export", help="Extract calibrated editable DNGs (and optional AMF sidecar)")
    e.add_argument("clip", type=Path)
    e.add_argument("--out-dir", type=Path, required=True)
    e.add_argument("--editable", choices=("dng", "gpr", "both"), default="dng")
    e.add_argument("--metadata-file", type=Path)
    e.add_argument("--export-amf", type=Path)
    e.add_argument("--recover", action="store_true")
    e.add_argument("--decoder-bin", type=Path)

    ren = sub.add_parser("render", help="Render a calibrated ProRes 422 HQ .mov from a .gvid clip")
    ren.add_argument("clip", type=Path)
    ren.add_argument("--output", type=Path, required=True)
    ren.add_argument("--look", type=Path, help="Optional gpr.look.v1 JSON (overrides embedded clip look)")
    ren.add_argument("--metadata-file", type=Path)
    ren.add_argument("--decoder-bin", type=Path)

    args = p.parse_args()
    {"record": cmd_record, "inspect": cmd_inspect, "recover": cmd_recover,
     "export": cmd_export, "render": cmd_render}[args.cmd](args)


if __name__ == "__main__":
    main()
