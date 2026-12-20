#!/usr/bin/env python3
"""Unified camera-to-Resolve CLI for single-file, crash-proof GPR/GVID RAW video.

Subcommands:
  record     Capture a single-file .gvid clip (from libcamera or a RAW fixture)
  live       Launch the HTTP MJPEG live cinema viewfinder (focus peaking, zebras, multi-take REC)
  inspect    Inspect header, codec (vc5/an01/bl01), END3 integrity, and embedded look
  recover    Recover all verified complete frames from a truncated/power-cut .gvid
  export     Extract calibrated editable DNGs (and optional ACES 2.0 AMF sidecar)
  mount      Mount a .gvid clip as a zero-copy virtual CinemaDNG folder (NFSv3 loopback)
  render     Stream-render a calibrated ProRes 422 HQ .mov via C++ gpr_render_pipe -> FFmpeg
  calibrate  Fit a sensor Poisson-Gaussian noise profile from static BL01 .gvid clips
"""
import argparse
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
sys.path.insert(0, str(TOOLS_DIR))

import gpr_mount
import raw_media
import stock_video
try:
    import gpr_calibrate_sensor
except ImportError:
    gpr_calibrate_sensor = None
try:
    import stock_look
except ImportError:
    stock_look = None


def find_binary(name: str, explicit: Path = None, hint_bin: Path = None) -> Path:
    if explicit:
        return explicit
    ext = ".exe" if os.name == "nt" and not name.endswith(".exe") else ""
    names = [name + ext, name] if ext else [name]
    roots = [
        REPO_ROOT / "bin",
        REPO_ROOT / "build/raw-video-sdk",
        REPO_ROOT / "build/raw-video-sdk/source/app/stock_video",
        REPO_ROOT / "build/raw-video",
        REPO_ROOT / "build/raw-video/source/app/stock_video",
        REPO_ROOT / "build-pi-cam",
        REPO_ROOT / "build-pi-cam/source/app/stock_video",
    ]
    if hint_bin:
        hp = Path(hint_bin).resolve().parent
        roots = [hp, hp.parent, hp.parent.parent, hp.parent.parent.parent] + roots
    for r in roots:
        for nm in names:
            for sub in (r / nm, r / "Release" / nm, r / "Debug" / nm):
                if sub.is_file() and os.access(sub, os.X_OK):
                    return sub
    which = shutil.which(name)
    if which:
        return Path(which)
    raise FileNotFoundError(f"Could not locate executable '{name}'; build with cmake --preset raw-video-sdk or pass its path.")


def run(cmd):
    res = subprocess.run([str(x) for x in cmd], capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"Command failed ({res.returncode}): {' '.join(map(str, cmd))}\n{res.stderr[-2000:]}")
    return res


def _prepare_clip_meta_with_look(clip_meta_path: Path, look_path: Path):
    if not look_path:
        return clip_meta_path, None
    look_data = stock_look.validate(json.loads(look_path.read_text()))
    base = json.loads(clip_meta_path.read_text()) if clip_meta_path else {"source_kind": "gpr_cam"}
    base["look"] = look_data
    tmp = tempfile.NamedTemporaryFile("w", suffix=".json", delete=False)
    json.dump(base, tmp)
    tmp.close()
    return Path(tmp.name), Path(tmp.name)


def cmd_record(args):
    clip_meta_path, clip_meta_tmp = _prepare_clip_meta_with_look(args.clip_metadata, args.look)
    try:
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
            if getattr(args, "black_level", None) is not None:
                cmd += ["--black-level", args.black_level]
            if getattr(args, "white_level", None) is not None:
                cmd += ["--white-level", args.white_level]
            if getattr(args, "noise_alpha", None) is not None:
                cmd += ["--noise-alpha", args.noise_alpha]
            if getattr(args, "noise_read_sigma", None) is not None:
                cmd += ["--noise-read-sigma", args.noise_read_sigma]
            if args.codec in ("an01", "an02", "an03") and getattr(args, "step_sigma", None) is not None:
                cmd += ["--step-sigma", args.step_sigma]
            if args.codec == "an03" and getattr(args, "caq", "off") != "off":
                cmd += ["--caq", args.caq]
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
                "--step-sigma", args.step_sigma,
            ]
            if args.width and args.height:
                cmd += ["--width", args.width, "--height", args.height]
            if args.shutter_us:
                cmd += ["--shutter-us", args.shutter_us]
            if args.gain:
                cmd += ["--gain", args.gain]
            if args.http_port:
                cmd += ["--http-port", args.http_port]
            if args.audio_device:
                cmd += ["--audio-device", args.audio_device]
            if args.prefer_16bit:
                cmd.append("--prefer-16bit")
            if args.camera_profile:
                cmd += ["--camera-profile", args.camera_profile]
            if getattr(args, "cinepi_redis", ""):
                cmd += ["--cinepi-redis", args.cinepi_redis]
            if clip_meta_path:
                cmd += ["--clip-metadata", clip_meta_path]
            res = run(cmd)
            print(res.stdout, end="")
    finally:
        if clip_meta_tmp and clip_meta_tmp.exists():
            clip_meta_tmp.unlink()


def cmd_live(args):
    clip_meta_path, clip_meta_tmp = _prepare_clip_meta_with_look(args.clip_metadata, args.look)
    try:
        libcam = find_binary("gpr_libcamera_app", args.libcamera_bin)
        cmd = [
            str(libcam),
            "--live",
            "--output-dir", str(args.out_dir),
            "--http-port", str(args.port),
            "--codec", str(args.codec),
            "--quality", str(args.quality),
            "--fps", str(args.fps),
            "--queue", str(args.queue),
            "--warmup-frames", str(args.warmup_frames),
            "--step-sigma", str(args.step_sigma),
        ]
        if args.width and args.height:
            cmd += ["--width", str(args.width), "--height", str(args.height)]
        if args.shutter_us:
            cmd += ["--shutter-us", str(args.shutter_us)]
        if args.gain:
            cmd += ["--gain", str(args.gain)]
        if args.audio_device:
            cmd += ["--audio-device", str(args.audio_device)]
        if args.prefer_16bit:
            cmd.append("--prefer-16bit")
        if args.camera_profile:
            cmd += ["--camera-profile", str(args.camera_profile)]
        if getattr(args, "cinepi_redis", ""):
            cmd += ["--cinepi-redis", str(args.cinepi_redis)]
        if clip_meta_path:
            cmd += ["--clip-metadata", str(clip_meta_path)]
        rc = subprocess.call(cmd)
        if rc != 0:
            raise SystemExit(rc)
    finally:
        if clip_meta_tmp and clip_meta_tmp.exists():
            clip_meta_tmp.unlink()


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

    with args.input.open("rb") as f:
        raw_hdr = f.read(64)
        raw_meta = f.read(header["_metadata_size"])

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


def _write_lossy_anscombe_dng(out_path: Path, u8_mosaic, inv_lut_u16, cfa_pattern: bytes,
                              black: int, white: int, jpeg_bytes: bytes):
    """Write a standard DNG 1.4 Lossy JPEG Bayer file with Tag 50712 LinearizationTable."""
    h, w = u8_mosaic.shape
    # Minimal standard TIFF/DNG IFD (sorted strictly by tag ID)
    entries = [
        (254, 4, 1, 0),                        # NewSubfileType = full-res
        (256, 4, 1, w),                        # ImageWidth
        (257, 4, 1, h),                        # ImageLength
        (258, 3, 1, 8),                        # BitsPerSample = 8
        (259, 3, 1, 7),                        # Compression = 7 (JPEG)
        (262, 3, 1, 32803),                    # Photometric = CFA
        (273, 4, 1, 0),                        # StripOffsets (patched below)
        (277, 3, 1, 1),                        # SamplesPerPixel
        (278, 4, 1, h),                        # RowsPerStrip
        (279, 4, 1, len(jpeg_bytes)),          # StripByteCounts
        (33421, 3, 2, struct.pack("<HH", 2, 2)),     # CFARepeatPatternDim
        (33422, 1, 4, cfa_pattern),                  # CFAPattern
        (50706, 1, 4, bytes([1, 4, 0, 0])),          # DNGVersion 1.4.0.0
        (50707, 1, 4, bytes([1, 4, 0, 0])),          # DNGBackwardVersion
        (50712, 3, 256, struct.pack("<256H", *[int(v) for v in inv_lut_u16])),  # LinearizationTable
        (50714, 3, 1, int(black)),             # BlackLevel
        (50717, 3, 1, int(white)),             # WhiteLevel
    ]
    ifd_offset = 8
    ifd_size = 2 + len(entries) * 12 + 4
    data_offset = ifd_offset + ifd_size
    extra_blobs = []
    ifd_rows = []
    cur_off = data_offset
    strip_idx = -1
    for idx, (tag, typ, cnt, val) in enumerate(entries):
        if tag == 273:
            strip_idx = idx
            ifd_rows.append(struct.pack("<HHII", tag, typ, cnt, 0))
            continue
        if isinstance(val, (bytes, bytearray)):
            if len(val) <= 4:
                raw4 = val.ljust(4, b"\x00")
                ifd_rows.append(struct.pack("<HHI4s", tag, typ, cnt, raw4))
            else:
                ifd_rows.append(struct.pack("<HHII", tag, typ, cnt, cur_off))
                extra_blobs.append(val)
                cur_off += len(val)
        else:
            ifd_rows.append(struct.pack("<HHII", tag, typ, cnt, int(val)))
    # Patch StripOffsets right after extra blobs
    ifd_rows[strip_idx] = struct.pack("<HHII", 273, 4, 1, cur_off)
    buf = bytearray()
    buf += b"II" + struct.pack("<HI", 42, ifd_offset)
    buf += struct.pack("<H", len(entries))
    for r in ifd_rows:
        buf += r
    buf += struct.pack("<I", 0)
    for blob in extra_blobs:
        buf += blob
    buf += jpeg_bytes
    out_path.write_bytes(buf)


def cmd_export_lossy_dng(args):
    """Export .gvid frames to compact 8-bit Lossy Anscombe DNG (Tag 50712) for native Resolve decode."""
    import io
    import numpy as np
    try:
        from PIL import Image
    except ImportError:
        sys.exit("ERROR: Pillow is required for export-lossy-dng (pip install pillow)")

    decoder = find_binary("stock_video", args.decoder_bin)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    cfa_map = {"RGGB": bytes([0, 1, 1, 2]), "GRBG": bytes([1, 0, 2, 1]),
               "GBRG": bytes([1, 2, 0, 1]), "BGGR": bytes([2, 1, 1, 0])}

    with tempfile.TemporaryDirectory(prefix="gpr_lossy_dng_") as td:
        tmp_dir = Path(td) / "extract"
        run([
            sys.executable, TOOLS_DIR / "stock_video.py", "extract", args.clip,
            "--decoder", decoder, "--out-dir", tmp_dir, "--editable", "dng",
        ])
        with args.clip.open("rb") as f:
            hdr = stock_video.read_header(f)
        w, h = int(hdr["width"]), int(hdr["height"])
        bits = int(hdr["sample_bits"])
        cfa_bytes = cfa_map.get(hdr.get("cfa", "RGGB"), bytes([0, 1, 1, 2]))
        white = (1 << bits) - 1 if bits < 16 else 65535
        black = 256 if bits == 12 else 0
        alpha = max(1e-4, float(args.alpha))
        rsig = max(0.25, float(args.read_sigma))
        c = 0.375 * alpha * alpha + rsig * rsig
        x_max = float(max(1, white - black))
        z0 = (2.0 / alpha) * math.sqrt(c)
        z1 = (2.0 / alpha) * math.sqrt(alpha * x_max + c)
        x_arr = np.maximum(0.0, np.arange(white + 1, dtype=np.float64) - black)
        fwd_lut = np.clip(np.rint(255.0 * (((2.0 / alpha) * np.sqrt(alpha * x_arr + c)) - z0) / (z1 - z0)), 0, 255).astype(np.uint8)
        q_arr = np.arange(256, dtype=np.float64) / 255.0
        zq = z0 + q_arr * (z1 - z0)
        xq = np.maximum(0.0, ((0.5 * alpha * zq) ** 2 - c) / alpha)
        inv_lut = np.clip(np.rint(black + xq), black, white).astype(np.uint16)
        inv_lut[0], inv_lut[255] = black, white

        src_dngs = sorted(tmp_dir.glob("*.dng"))
        if args.max_frames and args.max_frames > 0:
            src_dngs = src_dngs[:args.max_frames]
        total_out = 0
        for idx, dpath in enumerate(src_dngs):
            raw_bytes = dpath.read_bytes()
            pix = np.frombuffer(raw_bytes[-(w * h * 2):], dtype="<u2").reshape((h, w))
            u8 = fwd_lut[np.clip(pix, 0, white)]
            jbuf = io.BytesIO()
            Image.fromarray(u8, mode="L").save(jbuf, format="JPEG", quality=int(args.quality))
            jbytes = jbuf.getvalue()
            out_dng = args.out_dir / f"{args.clip.stem}_{idx:06d}.dng"
            _write_lossy_anscombe_dng(out_dng, u8, inv_lut, cfa_bytes, black, white, jbytes)
            total_out += out_dng.stat().st_size

    print(json.dumps({
        "schema": "gpr.export_lossy_dng.v1",
        "clip": str(args.clip),
        "out_dir": str(args.out_dir),
        "frames": len(src_dngs),
        "quality": int(args.quality),
        "total_mb": round(total_out / 1e6, 2),
        "avg_kb_per_frame": round((total_out / max(1, len(src_dngs))) / 1024.0, 1),
    }, indent=2))


def cmd_mount(args):
    gpr_mount.run_mount(
        args.clip, args.mountpoint,
        render_pipe_bin=args.render_pipe_bin,
        metadata_file=args.metadata_file,
        recover=args.recover,
        cache_frames=args.cache_frames,
        port=args.port,
        serve_only=args.serve_only,
        ready_file=args.ready_file,
        pad_drops=args.cfr_sync,
        show_in_finder=args.show_in_finder,
        backend=args.backend,
    )


def _illuminant_cct_k(code: int) -> float:
    return {
        17: 2856.0,  # Standard Light A (Tungsten)
        18: 4874.0,  # Standard Light B
        19: 6774.0,  # Standard Light C
        20: 5503.0,  # D55
        21: 6504.0,  # D65
        22: 7504.0,  # D75
        23: 5003.0,  # D50
        24: 3200.0,  # ISO Studio Tungsten
    }.get(int(code), 6504.0)


def _estimate_dual_illuminant_weight(asn, cm1, cm2, cct1_k: float, cct2_k: float) -> float:
    """Estimate mired interpolation weight w in [0, 1] (0 -> ill1, 1 -> ill2) from AsShotNeutral."""
    import numpy as np
    if abs(cct1_k - cct2_k) < 50.0:
        return 0.5
    mired1 = 1e6 / cct1_k
    mired2 = 1e6 / cct2_k
    # Compare observed AsShotNeutral R/B ratio against neutral predicted by CM1*XYZ(ill1) vs CM2*XYZ(ill2)
    xyz_a = np.array([1.09850, 1.00000, 0.35585], dtype=np.float64) if cct1_k < 4000.0 else np.array([0.95047, 1.0, 1.08883])
    xyz_d = np.array([0.95047, 1.00000, 1.08883], dtype=np.float64) if cct2_k > 5500.0 else np.array([0.96422, 1.0, 0.82521])
    n1 = np.maximum(1e-5, cm1 @ xyz_a)
    n2 = np.maximum(1e-5, cm2 @ xyz_d)
    r1 = math.log((n1[0] / n1[1]) / (n1[2] / n1[1]))
    r2 = math.log((n2[0] / n2[1]) / (n2[2] / n2[1]))
    ro = math.log(max(1e-5, asn[0] / asn[1]) / max(1e-5, asn[2] / asn[1]))
    if abs(r2 - r1) < 1e-5:
        return 0.5
    u = max(0.0, min(1.0, (ro - r1) / (r2 - r1)))
    mired_est = mired1 + u * (mired2 - mired1)
    return float(max(0.0, min(1.0, (mired_est - mired1) / (mired2 - mired1))))


def _extract_frame_cal_from_rmeta(rmeta: dict, sample_bits: int, d50_xyz, xyz_d50_to_rec709):
    import numpy as np
    tags = {t["code"]: t for t in rmeta.get("image", [])} if isinstance(rmeta, dict) else {}
    if 50714 in tags:
        bl_vals = raw_media.values(tags[50714])
        black = float(sum(bl_vals) / len(bl_vals))
    else:
        black = 0.0
    if 50717 in tags:
        white = float(raw_media.values(tags[50717])[0])
    else:
        white = float((1 << sample_bits) - 1)
    if 50728 in tags:
        asn = np.array(raw_media.values(tags[50728]), dtype=np.float64)
        wb = ((1.0 / asn) / (1.0 / asn[1])).astype(np.float32)
    else:
        asn = np.ones(3, dtype=np.float64)
        wb = np.ones(3, dtype=np.float32)

    w_dual = 0.0
    if 50721 in tags and 50722 in tags:
        cm1 = np.array(raw_media.values(tags[50721]), dtype=np.float64).reshape(3, 3)
        cm2 = np.array(raw_media.values(tags[50722]), dtype=np.float64).reshape(3, 3)
        cct1 = _illuminant_cct_k(raw_media.values(tags[50778])[0]) if 50778 in tags else 2856.0
        cct2 = _illuminant_cct_k(raw_media.values(tags[50779])[0]) if 50779 in tags else 6504.0
        w_dual = _estimate_dual_illuminant_weight(asn, cm1, cm2, cct1, cct2)
    else:
        cm1 = np.array(raw_media.values(tags[50721]), dtype=np.float64).reshape(3, 3) if 50721 in tags else None
        cm2 = None

    if 50964 in tags:
        fm1 = np.array(raw_media.values(tags[50964]), dtype=np.float64).reshape(3, 3)
        if 50965 in tags:
            fm2 = np.array(raw_media.values(tags[50965]), dtype=np.float64).reshape(3, 3)
            fm = (1.0 - w_dual) * fm1 + w_dual * fm2
        else:
            fm = fm1
        m = xyz_d50_to_rec709 @ fm
        m = (m / m.sum(axis=1, keepdims=True)).astype(np.float32)
    elif cm1 is not None:
        cm = ((1.0 - w_dual) * cm1 + w_dual * cm2) if cm2 is not None else cm1
        raw_ref = np.maximum(cm @ d50_xyz, 1e-4)
        m = xyz_d50_to_rec709 @ np.linalg.inv(cm) @ np.diag(raw_ref)
        m = (m / m.sum(axis=1, keepdims=True)).astype(np.float32)
    else:
        m = np.eye(3, dtype=np.float32)

    noise_s, noise_o = 3.0e-4, 1.0e-6
    if 51041 in tags:
        np_vals = raw_media.values(tags[51041])
        if len(np_vals) >= 2:
            noise_s = max(1e-9, float(np_vals[0]))
            noise_o = max(1e-12, float(np_vals[1]))
    return black, white, wb, m, noise_s, noise_o


def _parse_dng_warp_rectilinear(rmeta: dict):
    """Extract DNG 1.4 OpcodeList3 (tag 51022) WarpRectilinear (opcode 1) records as (plane, cx, cy, kr0..3, kt0..1)."""
    if not isinstance(rmeta, dict):
        return []
    tags = {t["code"]: t for t in rmeta.get("image", [])}
    if 51022 not in tags:
        return []
    data = raw_media.unpack_record(tags[51022])
    if len(data) < 4:
        return []
    (count,) = struct.unpack_from(">I", data, 0)
    pos = 4
    warps = []
    for _ in range(count):
        if pos + 16 > len(data):
            break
        op_id, _ver, _flags, size = struct.unpack_from(">4I", data, pos)
        pos += 16
        if pos + size > len(data):
            break
        body = data[pos:pos + size]
        pos += size
        if op_id != 1 or len(body) < 4 + 48 + 16:
            continue
        (n_planes,) = struct.unpack_from(">I", body, 0)
        if n_planes not in (1, 3) or len(body) < 4 + n_planes * 48 + 16:
            continue
        cx, cy = struct.unpack_from(">2d", body, 4 + n_planes * 48)
        for p_idx in range(n_planes):
            kr0, kr1, kr2, kr3, kt0, kt1 = struct.unpack_from(">6d", body, 4 + p_idx * 48)
            plane_id = -1 if n_planes == 1 else p_idx
            warps.append((plane_id, cx, cy, kr0, kr1, kr2, kr3, kt0, kt1))
    return warps


def _parse_dng_gain_maps(rmeta: dict):
    """Extract DNG 1.4 OpcodeList2 (tag 51009) GainMap (opcode 9) records as (phase, rows, cols, gains)."""
    if not isinstance(rmeta, dict):
        return []
    tags = {t["code"]: t for t in rmeta.get("image", [])}
    if 51009 not in tags:
        return []
    data = raw_media.unpack_record(tags[51009])
    if len(data) < 4:
        return []
    (count,) = struct.unpack_from(">I", data, 0)
    pos = 4
    maps = []
    for _ in range(count):
        if pos + 16 > len(data):
            break
        op_id, _ver, _flags, size = struct.unpack_from(">4I", data, pos)
        pos += 16
        if pos + size > len(data):
            break
        body = data[pos:pos + size]
        pos += size
        if op_id != 9 or len(body) < 76:
            continue
        top, left, _bot, _right, _plane, _planes, rp, cp = struct.unpack_from(">8I", body, 0)
        rows, cols, _dv, _dh, _ov, _oh, mplanes = struct.unpack_from(">2I4dI", body, 32)
        n_floats = rows * cols * mplanes
        if rows < 2 or cols < 2 or mplanes < 1 or len(body) < 76 + 4 * n_floats:
            continue
        vals = struct.unpack_from(f">{n_floats}f", body, 76)
        if mplanes > 1:
            vals = vals[0::mplanes]
        phase = -1 if (rp == 1 and cp == 1) else ((top & 1) * 2 + (left & 1))
        maps.append((phase, rows, cols, vals))
    return maps


def _scan_clip_frame_calibrations(clip_path: Path, ext_meta: dict, recover: bool):
    import numpy as np
    d50_xyz = np.array([0.96422, 1.00000, 0.82521], dtype=np.float64)
    xyz_d50_to_rec709 = np.array([
        [ 3.1338561, -1.6168667, -0.4906146],
        [-0.9787684,  1.9161415,  0.0334540],
        [ 0.0719453, -0.2289914,  1.4052427],
    ], dtype=np.float64)

    cals = []
    gain_maps = _parse_dng_gain_maps(ext_meta) if ext_meta else []
    warp_planes = _parse_dng_warp_rectilinear(ext_meta) if ext_meta else []
    with clip_path.open("rb") as f:
        hdr = stock_video.read_header(f)
        bits = hdr["sample_bits"]
        fixed_cal = _extract_frame_cal_from_rmeta(ext_meta, bits, d50_xyz, xyz_d50_to_rec709) if ext_meta else None
        if hdr["version"] == 2:
            while True:
                rec_hdr = f.read(32)
                if len(rec_hdr) < 32:
                    break
                magic, _, _, _, _, psize, _ = struct.unpack("<4sHHQQQI", rec_hdr)
                if magic != b"FRM2":
                    break
                f.seek(psize, os.SEEK_CUR)
                cals.append(fixed_cal or (0.0, float((1 << bits) - 1), np.ones(3), np.eye(3), 3.0e-4, 1.0e-6))
        else:
            f.seek(64 + hdr["_metadata_size"])
            file_len = clip_path.stat().st_size
            clip_rmeta = None
            if isinstance(hdr.get("metadata"), dict):
                hm = hdr["metadata"]
                clip_rmeta = hm if hm.get("schema") == raw_media.SCHEMA else hm.get("raw_metadata")
            if not gain_maps and clip_rmeta:
                gain_maps = _parse_dng_gain_maps(clip_rmeta)
            if not warp_planes and clip_rmeta:
                warp_planes = _parse_dng_warp_rectilinear(clip_rmeta)
            while True:
                rec = f.read(48)
                if len(rec) < 48 or rec[:4] == b"END3":
                    break
                if rec[:4] != b"FRM3":
                    break
                _, rbytes, _, _, psize, msize, _, _, hcrc = struct.unpack("<4sIQQQIIII", rec)
                if rbytes != 48 or zlib.crc32(rec[:44]) != hcrc:
                    if recover:
                        break
                    raise ValueError("Corrupt FRM3 header")
                fmeta_bytes = f.read(msize) if msize else b""
                if len(fmeta_bytes) != msize or (f.tell() + psize > file_len):
                    if recover:
                        break
                    raise ValueError("Truncated FRM3 payload")
                f.seek(psize, os.SEEK_CUR)
                if fixed_cal:
                    cals.append(fixed_cal)
                else:
                    fmeta = stock_video.decode_metadata(fmeta_bytes) if fmeta_bytes else None
                    rmeta = None
                    if isinstance(fmeta, dict):
                        rmeta = fmeta if fmeta.get("schema") == raw_media.SCHEMA else fmeta.get("raw_metadata")
                    if rmeta is None:
                        rmeta = clip_rmeta
                    if not gain_maps and rmeta:
                        gain_maps = _parse_dng_gain_maps(rmeta)
                    if not warp_planes and rmeta:
                        warp_planes = _parse_dng_warp_rectilinear(rmeta)
                    cals.append(_extract_frame_cal_from_rmeta(rmeta, bits, d50_xyz, xyz_d50_to_rec709))
    return hdr, cals, gain_maps, warp_planes


def _detect_wav_pcm_codec(wav_path: Path) -> str:
    """Return optimal lossless QuickTime PCM codec ('pcm_s16le', 'pcm_s24le', or 'pcm_f32le') for a WAV sidecar."""
    try:
        with wav_path.open("rb") as f:
            hdr = f.read(64)
        idx = hdr.find(b"fmt ")
        if idx >= 0 and idx + 24 <= len(hdr):
            kind, _ch, _rate, _br, _blk, bits = struct.unpack_from("<HHIIHH", hdr, idx + 8)
            if kind == 3 and bits == 32:
                return "pcm_f32le"
            if bits == 24:
                return "pcm_s24le"
    except Exception:
        pass
    return "pcm_s16le"


def _detect_best_encoder(ffmpeg: str, requested: str) -> str:
    if requested != "auto":
        return requested
    if sys.platform == "darwin":
        try:
            res = subprocess.run([ffmpeg, "-hide_banner", "-encoders"], capture_output=True, text=True, timeout=5)
            if "prores_videotoolbox" in res.stdout:
                return "prores_vt"
        except Exception:
            pass
    return "prores_ks"


def _encoder_ffmpeg_args(enc: str):
    if enc == "prores_vt":
        return [
            "-c:v", "prores_videotoolbox", "-profile:v", "3", "-pix_fmt", "p210le",
            "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709",
        ]
    if enc == "prores_aw":
        return [
            "-c:v", "prores_aw", "-profile:v", "3", "-pix_fmt", "yuv422p10le", "-threads", "0",
            "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709",
        ]
    if enc == "dnxhr":
        return [
            "-c:v", "dnxhd", "-profile:v", "dnxhr_hqx", "-pix_fmt", "yuv422p10le", "-threads", "0",
            "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709",
        ]
    return [
        "-c:v", "prores_ks", "-profile:v", "3", "-pix_fmt", "yuv422p10le", "-threads", "0",
        "-color_primaries", "bt709", "-color_trc", "bt709", "-colorspace", "bt709",
    ]


def cmd_render(args):
    """Stream-render a calibrated ProRes 422 HQ .mov via C++ gpr_render_pipe -> FFmpeg (zero temp TIFFs)."""
    if args.output.exists():
        raise FileExistsError(f"Output already exists: {args.output}")
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg is required for ProRes rendering")

    t0 = time.monotonic()
    ext_meta = stock_video.decode_metadata(args.metadata_file.read_bytes()) if args.metadata_file else None
    hdr, cals, gain_maps, warp_planes = _scan_clip_frame_calibrations(args.clip, ext_meta, args.recover)
    if not cals:
        raise RuntimeError("No readable frames in clip")
    fps = max(1, round(hdr["fps_num"] / hdr["fps_den"]))

    if args.look:
        look = stock_look.validate(json.loads(args.look.read_text()))
    elif isinstance(hdr.get("metadata"), dict) and hdr["metadata"].get("look"):
        look = stock_look.validate(hdr["metadata"]["look"])
    else:
        look = stock_look.default_look("neutral-reference", exposure_ev=0.0)

    render_pipe = find_binary("gpr_render_pipe", args.render_pipe_bin, hint_bin=args.decoder_bin)
    cdl = look["cdl"]
    grain = look.get("grain") or {}
    g_sigma = float(grain.get("sigma", 0.0)) if grain.get("enabled") else 0.0
    g_seed = int(grain.get("seed_base", 0))
    tone_curve = look.get("tone_curve") if isinstance(look.get("tone_curve"), dict) else {}
    h_knee = float(look.get("highlight_knee", tone_curve.get("highlight_knee", 0.0)))
    resolved_transfer = args.transfer
    if resolved_transfer == "auto":
        tc_type = str(tone_curve.get("type", "filmic")).lower()
        resolved_transfer = tc_type if tc_type in ("filmic", "logc", "rec709") else "filmic"

    clip_meta = hdr.get("metadata") if isinstance(hdr.get("metadata"), dict) else {}
    lens_meta = clip_meta.get("lens") if isinstance(clip_meta.get("lens"), dict) else {}
    lens_name = str(lens_meta.get("name", ""))
    lens_fstop = str(lens_meta.get("fstop", ""))
    lens_correction_intent = bool(lens_meta.get("psf_deconvolve", True))

    apply_shading = (not args.no_shading) and lens_correction_intent
    apply_ca = (not args.no_ca) and lens_correction_intent

    psf_prof = None
    if getattr(args, "psf", None):
        raw_psf = json.loads(args.psf.read_text())
        psf_prof = raw_psf.get("psf_profile") if raw_psf.get("schema") == "gpr.camera_profile.v1" else raw_psf
    elif clip_meta.get("psf_profile"):
        psf_prof = clip_meta["psf_profile"]
    elif lens_correction_intent and "16mm" in lens_name.lower():
        for cand in (
            REPO_ROOT / "calibration" / "imx477_16mm_profile.json",
            REPO_ROOT / "calibration" / "imx477_profile.json",
        ):
            if cand.is_file():
                try:
                    raw_psf = json.loads(cand.read_text())
                    psf_prof = raw_psf.get("psf_profile") if raw_psf.get("schema") == "gpr.camera_profile.v1" else raw_psf
                    break
                except Exception:
                    pass
    use_psf = bool(psf_prof and psf_prof.get("zone_kernels") and not args.no_psf and (bool(getattr(args, "psf", None)) or lens_correction_intent))

    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False) as sf:
        spec_file = Path(sf.name)
        sf.write(
            f"LOOK {look['exposure_ev']:.6f} "
            f"{cdl['slope'][0]:.6f} {cdl['slope'][1]:.6f} {cdl['slope'][2]:.6f} "
            f"{cdl['offset'][0]:.6f} {cdl['offset'][1]:.6f} {cdl['offset'][2]:.6f} "
            f"{cdl['power'][0]:.6f} {cdl['power'][1]:.6f} {cdl['power'][2]:.6f} "
            f"{cdl['saturation']:.6f} {h_knee:.6f} "
            f"{g_sigma:.6f} {g_seed}\n"
        )
        if apply_shading:
            for phase, rows, cols, vals in gain_maps:
                v_str = " ".join(f"{float(v):.6f}" for v in vals)
                sf.write(f"GAINMAP {phase} {rows} {cols} {v_str}\n")
        if apply_ca:
            for pl, cx, cy, kr0, kr1, kr2, kr3, kt0, kt1 in warp_planes:
                sf.write(
                    f"WARP {pl} {cx:.7f} {cy:.7f} "
                    f"{kr0:.8f} {kr1:.8f} {kr2:.8f} {kr3:.8f} {kt0:.8f} {kt1:.8f}\n"
                )
        if use_psf:
            ks = int(psf_prof.get("kernel_size", 7))
            zk = psf_prof["zone_kernels"]
            for zr in range(min(3, len(zk))):
                for zc in range(min(3, len(zk[zr]))):
                    flat_k = " ".join(f"{float(v):.7f}" for row in zk[zr][zc] for v in row)
                    sf.write(f"PSF {zr} {zc} {ks} {flat_k}\n")
        for black, white, wb, m, noise_s, noise_o in cals:
            m_flat = " ".join(f"{float(v):.7f}" for v in m.reshape(-1))
            sf.write(
                f"FRAME {black:.4f} {white:.4f} {float(wb[0]):.6f} {float(wb[1]):.6f} {float(wb[2]):.6f} "
                f"{m_flat} {noise_s:.8e} {noise_o:.8e}\n"
            )

    try:
        pipe_cmd = [
            str(render_pipe),
            "--clip", str(args.clip),
            "--spec", str(spec_file),
            "--demosaic", str(args.demosaic),
            "--transfer", str(resolved_transfer),
            "--highlight-recovery", str(args.highlight_recovery),
            "--dpc", "off" if args.no_dpc else "on",
            "--ca-correct", "on" if apply_ca else "off",
            "--psf-deconvolve", "on" if use_psf else "off",
            "--psf-iters", str(args.psf_iters),
            "--temporal-denoise", str(args.temporal_denoise),
            "--temporal-strength", f"{float(args.temporal_strength):.4f}",
            "--threads", str(args.threads),
        ]
        if args.recover:
            pipe_cmd.append("--recover")

        wav_sidecar = None
        if not args.no_audio:
            if args.audio:
                if not args.audio.is_file():
                    raise FileNotFoundError(f"Audio file not found: {args.audio}")
                wav_sidecar = args.audio
            else:
                for cand in (args.clip.with_suffix(".wav"), Path(str(args.clip) + ".wav")):
                    if cand.is_file():
                        wav_sidecar = cand
                        break

        ff_cmd = [
            ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
            "-f", "rawvideo", "-pix_fmt", "rgb48le",
            "-s", f"{hdr['width']}x{hdr['height']}",
            "-r", str(fps),
            "-i", "pipe:0",
        ]
        has_audio = wav_sidecar is not None and wav_sidecar.is_file()
        pcm_codec = None
        if has_audio:
            pcm_codec = _detect_wav_pcm_codec(wav_sidecar)
            for sync_cand in (Path(str(args.clip) + ".audio_sync.json"), args.clip.with_suffix(".audio_sync.json")):
                if sync_cand.is_file():
                    sdata = json.loads(sync_cand.read_text())
                    lead_s = float(sdata.get("video_minus_audio_offset_ms", 0.0)) / 1000.0
                    if abs(lead_s) > 0.002:
                        ff_cmd += ["-ss", f"{max(0.0, lead_s):.4f}"]
                    break
            ff_cmd += ["-i", str(wav_sidecar)]

        chosen_enc = _detect_best_encoder(ffmpeg, getattr(args, "encoder", "auto"))
        ff_cmd += _encoder_ffmpeg_args(chosen_enc)
        if has_audio:
            ff_cmd += ["-c:a", pcm_codec, "-shortest"]
        ff_cmd += ["-movflags", "+faststart", str(args.output)]

        p_src = subprocess.Popen(pipe_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        p_ff = subprocess.Popen(ff_cmd, stdin=p_src.stdout, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        p_src.stdout.close()
        _, ff_err = p_ff.communicate()
        src_err = p_src.stderr.read()
        p_src.stderr.close()
        rc_src = p_src.wait()
        if rc_src != 0:
            raise RuntimeError(f"gpr_render_pipe failed ({rc_src}): {src_err.decode('utf-8', 'replace')}")
        if p_ff.returncode != 0:
            raise RuntimeError(f"ffmpeg failed ({p_ff.returncode}): {ff_err.decode('utf-8', 'replace')}")
    finally:
        if spec_file.exists():
            spec_file.unlink()

    elapsed_s = max(1e-6, time.monotonic() - t0)
    print(json.dumps({
        "schema": "gpr.cam_render.v1",
        "engine": "gpr_render_pipe_cpp",
        "video_encoder": chosen_enc,
        "demosaic": args.demosaic,
        "defect_pixel_correction": not args.no_dpc,
        "lateral_ca_correction": bool(warp_planes) and apply_ca,
        "psf_deconvolution": use_psf,
        "lens_correction": lens_correction_intent,
        "lens_name": lens_name,
        "lens_fstop": lens_fstop,
        "transfer": resolved_transfer,
        "temporal_denoise": args.temporal_denoise,
        "gain_map_planes": len(gain_maps) if apply_shading else 0,
        "clip": str(args.clip),
        "output": str(args.output),
        "codec": hdr["codec"],
        "frames": len(cals),
        "fps": fps,
        "render_elapsed_s": round(elapsed_s, 3),
        "render_fps": round(len(cals) / elapsed_s, 2),
        "look_name": look["name"],
        "look_sha256": stock_look.recipe_sha256(look),
        "audio_muxed": bool(has_audio),
        "audio_codec": pcm_codec,
        "bytes": args.output.stat().st_size,
    }, indent=2))


def cmd_calibrate(args):
    {
        "imx477-profile": gpr_calibrate_sensor.cmd_imx477_default,
        "flat-field": gpr_calibrate_sensor.cmd_flat_field,
        "dark-frame": gpr_calibrate_sensor.cmd_dark_frame,
        "color-chart": gpr_calibrate_sensor.cmd_color_chart,
        "lens-geometry": gpr_calibrate_sensor.cmd_lens_geometry,
        "psf": gpr_calibrate_sensor.cmd_psf,
        "compile-profile": gpr_calibrate_sensor.cmd_compile_profile,
        "analyze": gpr_calibrate_sensor.cmd_analyze,
    }[args.cal_cmd](args)


def _decode_lj92_page(dng_path: Path, page) -> "np.ndarray":
    """Zero-dependency fallback decoder for Lossless JPEG (TIFF compression=7) DNG pages using gpr_lj92_decode."""
    import numpy as np
    lj92_bin = find_binary("gpr_lj92_decode")
    h, w = int(page.shape[0]), int(page.shape[1])
    offsets = list(page.dataoffsets)
    counts = list(page.databytecounts)
    out = np.zeros((h, w), dtype=np.uint16)

    with dng_path.open("rb") as fh:
        if page.is_tiled:
            tw = int(page.tilewidth)
            th = int(page.tilelength)
            cols = (w + tw - 1) // tw
            for idx, (off, cnt) in enumerate(zip(offsets, counts)):
                fh.seek(int(off))
                blob = fh.read(int(cnt))
                res = subprocess.run([str(lj92_bin)], input=blob, capture_output=True, check=True)
                tile = np.frombuffer(res.stdout, dtype="<u2").reshape(th, tw)
                tr = (idx // cols) * th
                tc = (idx % cols) * tw
                eh = min(th, h - tr)
                ew = min(tw, w - tc)
                out[tr:tr + eh, tc:tc + ew] = tile[:eh, :ew]
        else:
            row_cursor = 0
            for off, cnt in zip(offsets, counts):
                fh.seek(int(off))
                blob = fh.read(int(cnt))
                res = subprocess.run([str(lj92_bin)], input=blob, capture_output=True, check=True)
                strip = np.frombuffer(res.stdout, dtype="<u2")
                s_rows = min(h - row_cursor, strip.size // w)
                out[row_cursor:row_cursor + s_rows, :] = strip[:s_rows * w].reshape(s_rows, w)
                row_cursor += s_rows
    return out


def _read_dng_bayer_and_tags(dng_path: Path):
    """Read raw Bayer uint16 array and TIFF/DNG tag dictionary from a DNG (including SubIFDs & LJ92)."""
    import tifffile
    with tifffile.TiffFile(dng_path) as tf:
        best_page = tf.pages[0]
        tags = {t.name: t.value for t in best_page.tags.values()}
        for p in tf.pages:
            if p.subifds:
                for sp in p.subifds:
                    if sp.shape[0] > best_page.shape[0]:
                        best_page = sp
                        st = {t.name: t.value for t in sp.tags.values()}
                        st.update({k: v for k, v in tags.items() if k not in st})
                        tags = st
        try:
            arr = best_page.asarray()
        except ValueError as exc:
            if "imagecodecs" in str(exc) or "COMPRESSION.JPEG" in str(exc):
                arr = _decode_lj92_page(dng_path, best_page)
            else:
                raise
    return arr, tags


def _build_raw_meta_from_dng_tags(tags: dict, w: int, h: int, cfa: str, sample_bits: int,
                                  black_level: float, white_level: float) -> dict:
    """Build a valid gpr.raw_metadata.v1 dictionary from tifffile DNG tags (for LJ92/compressed DNGs)."""
    def _srational_bytes(vals):
        out = bytearray()
        for v in vals:
            num = int(round(float(v) * 10000.0))
            out += struct.pack("<ii", num, 10000)
        return bytes(out)

    def _rational_bytes(vals):
        out = bytearray()
        for v in vals:
            num = max(1, int(round(float(v) * 10000.0)))
            out += struct.pack("<II", num, 10000)
        return bytes(out)

    def _tag_floats(val, default):
        if val is None:
            return default
        if isinstance(val, (int, float)):
            return [float(val)]
        arr = np.asarray(val, dtype=np.float64).reshape(-1)
        if arr.size % 2 == 0 and isinstance(val, tuple) and len(val) >= 2 and isinstance(val[0], (int, np.integer)):
            # tifffile rational tuples (num, den, ...)
            out = []
            for i in range(0, arr.size, 2):
                out.append(float(arr[i]) / max(1.0, float(arr[i + 1])))
            return out
        return [float(x) for x in arr]

    import base64
    def _rec(code, dtype, count, raw_bytes):
        return {"tag": code, "type": dtype, "count": count, "data": base64.b64encode(raw_bytes).decode("ascii")}

    cm1 = _tag_floats(tags.get("ColorMatrix1"), [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0])
    if len(cm1) != 9:
        cm1 = [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0]
    asn = _tag_floats(tags.get("AsShotNeutral"), [1.0, 1.0, 1.0])
    if len(asn) != 3:
        asn = [1.0, 1.0, 1.0]
    cfa_map = {"R": 0, "G": 1, "B": 2}
    cfa_bytes = bytes(cfa_map[ch] for ch in cfa)
    make = (str(tags.get("Make", "CinemaDNG")) + "\x00").encode("ascii", errors="ignore")
    model = (str(tags.get("Model", "RAW")) + "\x00").encode("ascii", errors="ignore")
    bl_i = max(0, int(round(black_level)))
    wl_i = max(1, int(round(white_level)))
    rec_list = [
        _rec(271, 2, len(make), make),
        _rec(272, 2, len(model), model),
        _rec(33421, 3, 2, struct.pack("<HH", 2, 2)),
        _rec(33422, 1, 4, cfa_bytes),
        _rec(50706, 1, 4, bytes([1, 4, 0, 0])),
        _rec(50714, 4, 1, struct.pack("<I", bl_i)),
        _rec(50717, 4, 1, struct.pack("<I", wl_i)),
        _rec(50721, 10, 9, _srational_bytes(cm1)),
        _rec(50728, 5, 3, _rational_bytes(asn)),
        _rec(50778, 3, 1, struct.pack("<H", 21)),  # D65
    ]
    return {
        "schema": raw_media.SCHEMA,
        "width": w,
        "height": h,
        "cfa": cfa,
        "sample_bits": sample_bits,
        "tags": rec_list,
    }


def cmd_ingest(args):
    """Batch-ingest a CinemaDNG folder into a single calibrated, crash-proof .gvid clip."""
    import numpy as np
    if args.output.exists():
        raise FileExistsError(f"Output already exists: {args.output}")
    dng_dir = args.dng_dir
    if not dng_dir.is_dir():
        raise NotADirectoryError(f"CinemaDNG folder not found: {dng_dir}")
    dng_files = sorted(
        p for p in dng_dir.iterdir()
        if p.is_file() and p.suffix.lower() == ".dng" and not p.name.startswith("._")
    )
    if not dng_files:
        raise FileNotFoundError(f"No .dng files found in {dng_dir}")
    if args.max_frames and args.max_frames > 0:
        dng_files = dng_files[:args.max_frames]

    t0 = time.monotonic()
    arr0, tags0 = _read_dng_bayer_and_tags(dng_files[0])
    h, w = int(arr0.shape[0]), int(arr0.shape[1])
    bps_tag = int(tags0.get("BitsPerSample", 12))
    sample_bits = bps_tag if bps_tag in (12, 14, 16) else 12
    max_code = (1 << sample_bits) - 1
    cfa_lut = {0: "R", 1: "G", 2: "B"}
    cfa_pat = tags0.get("CFAPattern", (0, 1, 1, 2))
    cfa = "".join(cfa_lut[int(v)] for v in cfa_pat)
    bl_raw = tags0.get("BlackLevel", 0)
    black_level = float(np.mean(bl_raw)) if isinstance(bl_raw, (tuple, list, np.ndarray)) else float(bl_raw)
    wl_raw = tags0.get("WhiteLevel", max_code)
    white_level = float(wl_raw[0]) if isinstance(wl_raw, (tuple, list, np.ndarray)) else float(wl_raw)
    white_level = min(float(max_code), max(1.0, white_level))

    # Extract full gpr.raw_metadata.v1 calibration (fallback to tifffile tags for LJ92 compressed DNGs)
    try:
        rmeta = raw_media.extract(dng_files[0], sample_bits)
    except Exception:
        rmeta = _build_raw_meta_from_dng_tags(tags0, w, h, cfa, sample_bits, black_level, white_level)

    # Estimate empirical single-frame temporal noise sigma from frames 0 & 1 if auto-noise enabled
    read_sigma = args.noise_read_sigma
    noise_alpha = args.noise_alpha
    if args.codec in ("an01", "an02", "an03") and read_sigma is None and not args.no_auto_noise and len(dng_files) >= 2:
        a0 = np.where(arr0 > max_code, 0, arr0).astype(np.float64)
        arr1, _ = _read_dng_bayer_and_tags(dng_files[1])
        a1 = np.where(arr1 > max_code, 0, arr1).astype(np.float64)
        diff = a1 - a0
        bh, bw = max(1, h // 16), max(1, w // 16)
        blocks = diff[:bh * 16, :bw * 16].reshape(bh, 16, bw, 16).transpose(0, 2, 1, 3)
        blk_var = np.var(blocks, axis=(2, 3)) / 2.0
        q_mask = blk_var <= np.percentile(blk_var, 20)
        read_sigma = max(0.5, float(np.sqrt(max(float(np.median(blk_var[q_mask])), 0.25))))
        if noise_alpha is None:
            noise_alpha = 0.08 if sample_bits == 12 else (0.25 if sample_bits == 14 else 1.0)

    capture = find_binary("gpr_capture_app", args.capture_bin)
    with tempfile.TemporaryDirectory(prefix="gpr_ingest_") as td:
        meta_path = Path(td) / "dng_cal.json"
        meta_path.write_text(json.dumps(rmeta))
        clip_meta_path = Path(td) / "clip_meta.json"
        clip_meta = {
            "source_kind": "cinemadng_ingest",
            "source_dir": dng_dir.name,
            "raw_metadata": rmeta,
        }
        if args.look:
            clip_meta["look"] = stock_look.validate(json.loads(args.look.read_text()))
        clip_meta_path.write_text(json.dumps(clip_meta))

        cmd = [
            str(capture),
            "--input-stdin",
            "--output", str(args.output),
            "--width", str(w), "--height", str(h),
            "--cfa", cfa, "--sample-bits", str(sample_bits),
            "--codec", args.codec, "--quality", str(args.quality),
            "--frames", str(len(dng_files)),
            "--fps-num", str(args.fps), "--fps-den", "1",
            "--queue", "4", "--submit-timeout-ms", "60000",
            "--workspace-mib", "0",
            "--source-metadata", str(meta_path),
            "--clip-metadata", str(clip_meta_path),
        ]
        if args.codec in ("an01", "an02", "an03"):
            cmd += [
                "--black-level", str(max(0, int(round(black_level)))),
                "--white-level", str(max(1, int(round(white_level)))),
                "--step-sigma", f"{float(args.step_sigma):.4f}",
            ]
            if read_sigma is not None:
                cmd += ["--noise-read-sigma", f"{float(read_sigma):.4f}"]
            if args.codec == "an03" and getattr(args, "caq", "off") != "off":
                cmd += ["--caq", args.caq]
            if noise_alpha is not None:
                cmd += ["--noise-alpha", f"{float(noise_alpha):.5f}"]

        proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        in_bytes = 0
        try:
            for idx, dp in enumerate(dng_files):
                in_bytes += dp.stat().st_size
                arr = arr0 if idx == 0 else _read_dng_bayer_and_tags(dp)[0]
                if arr.shape != (h, w):
                    raise ValueError(f"Frame geometry mismatch in {dp.name}: {arr.shape} != {(h, w)}")
                clean = np.where(arr > max_code, 0, arr).astype("<u2", copy=False)
                proc.stdin.write(clean.tobytes())
            proc.stdin.close()
            proc.stdin = None
        except BrokenPipeError:
            try:
                proc.stdin.close()
            except Exception:
                pass
            proc.stdin = None
        out_s, err_s = proc.communicate()
        if proc.returncode != 0:
            raise RuntimeError(f"gpr_capture_app ingest failed ({proc.returncode}): {err_s.decode('utf-8', 'ignore')[-2000:]}")

    out_bytes = args.output.stat().st_size
    elapsed = time.monotonic() - t0
    print(json.dumps({
        "schema": "gpr.cam.ingest.v1",
        "source_dir": str(dng_dir),
        "output": str(args.output),
        "codec": args.codec.upper(),
        "width": w,
        "height": h,
        "cfa": cfa,
        "sample_bits": sample_bits,
        "fps": args.fps,
        "frames": len(dng_files),
        "input_dng_bytes": in_bytes,
        "output_gvid_bytes": out_bytes,
        "compression_ratio_vs_dng": round(in_bytes / max(1, out_bytes), 3),
        "output_mb_s_at_fps": round((out_bytes / len(dng_files)) * args.fps / 1e6, 2),
        "step_sigma": float(args.step_sigma) if args.codec in ("an01", "an02", "an03") else None,
        "read_sigma_adu": round(float(read_sigma), 3) if read_sigma is not None else None,
        "elapsed_s": round(elapsed, 3),
    }, indent=2))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    r = sub.add_parser("record", help="Record a single-file .gvid clip (libcamera or RAW fixture)")
    r.add_argument("--output", type=Path, required=True)
    r.add_argument("--codec", choices=("vc5", "an01", "an02", "an03", "bl01"), default="an03")
    r.add_argument("--quality", type=int, choices=range(6), default=3)
    r.add_argument("--frames", type=int, default=120)
    r.add_argument("--warmup-frames", type=int, default=15)
    r.add_argument("--fps", type=int, default=24)
    r.add_argument("--queue", type=int, default=8)
    r.add_argument("--width", type=int, default=0)
    r.add_argument("--height", type=int, default=0)
    r.add_argument("--shutter-us", type=int, default=0, help="Manual shutter speed in microseconds (0 = AE)")
    r.add_argument("--gain", type=float, default=0.0, help="Manual analogue gain (0 = AGC)")
    r.add_argument("--step-sigma", type=float, default=0.50, help="AN01/AN02/AN03 quantization step in noise sigma units")
    r.add_argument("--caq", choices=("off", "medium", "high"), default="off", help="AN03 Component-Aware Quantization (high = quarter-res 4:2:0 chroma)")
    r.add_argument("--noise-alpha", type=float, default=None, help="Calibrated shot-noise slope (ADU/e-) for AN01/AN02 fixture replay")
    r.add_argument("--noise-read-sigma", type=float, default=None, help="Calibrated read-noise std (ADU) for AN01/AN02 fixture replay")
    r.add_argument("--black-level", type=int, default=None, help="Sensor black level (ADU) override for AN01/AN02 fixture replay")
    r.add_argument("--white-level", type=int, default=None, help="Sensor white level (ADU) override for AN01/AN02 fixture replay")
    r.add_argument("--http-port", type=int, default=0, help="Optional HTTP port for live browser viewfinder")
    r.add_argument("--audio-device", default="", help="Optional ALSA audio device for synchronized WAV sidecar")
    r.add_argument("--prefer-16bit", action="store_true", help="Keep 16-bit RP1 CFE words instead of native 12-bit")
    r.add_argument("--cfa", default="RGGB")
    r.add_argument("--sample-bits", type=int, choices=(12, 14, 16), default=12)
    r.add_argument("--workspace-mib", type=int, default=128)
    r.add_argument("--input", type=Path, help="Optional RAW fixture input (omit for live libcamera capture)")
    r.add_argument("--source-metadata", type=Path, help="Optional per-frame calibration JSON for fixture replay")
    r.add_argument("--clip-metadata", type=Path, help="Optional clip metadata JSON")
    r.add_argument("--camera-profile", type=Path, help="Optional gpr.camera_profile.v1 JSON for calibrated sensor/lens tags")
    r.add_argument("--cinepi-redis", default="", help="Optional CinePi Redis endpoint (e.g. 127.0.0.1:6379) for GPIO/OLED sync")
    r.add_argument("--look", type=Path, help="Optional gpr.look.v1 JSON to embed in clip metadata")
    r.add_argument("--paced", action="store_true")
    r.add_argument("--capture-bin", type=Path)
    r.add_argument("--libcamera-bin", type=Path)

    lv = sub.add_parser("live", help="Launch live browser cinema viewfinder (focus peaking, zebras, multi-take REC)")
    lv.add_argument("--out-dir", type=Path, required=True, help="Directory where recorded takes will be saved")
    lv.add_argument("--port", type=int, default=8080, help="HTTP port for browser HUD (default 8080)")
    lv.add_argument("--codec", choices=("vc5", "an01", "an02", "an03", "bl01"), default="an03")
    lv.add_argument("--quality", type=int, choices=range(6), default=3)
    lv.add_argument("--fps", type=int, default=24)
    lv.add_argument("--queue", type=int, default=12)
    lv.add_argument("--warmup-frames", type=int, default=10)
    lv.add_argument("--width", type=int, default=2028)
    lv.add_argument("--height", type=int, default=1520)
    lv.add_argument("--shutter-us", type=int, default=0)
    lv.add_argument("--gain", type=float, default=0.0)
    lv.add_argument("--step-sigma", type=float, default=0.50)
    lv.add_argument("--audio-device", default="")
    lv.add_argument("--prefer-16bit", action="store_true")
    lv.add_argument("--clip-metadata", type=Path)
    lv.add_argument("--camera-profile", type=Path, help="Optional gpr.camera_profile.v1 JSON for calibrated sensor/lens tags")
    lv.add_argument("--cinepi-redis", default="", help="Optional CinePi Redis endpoint (e.g. 127.0.0.1:6379) for GPIO/OLED sync")
    lv.add_argument("--look", type=Path)
    lv.add_argument("--libcamera-bin", type=Path)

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

    el = sub.add_parser("export-lossy-dng",
                        help="Native NLE fallback: export .gvid frames as compact 8-bit Lossy Anscombe DNG (Tag 50712) readable natively in DaVinci Resolve")
    el.add_argument("clip", type=Path)
    el.add_argument("--out-dir", type=Path, required=True)
    el.add_argument("--quality", type=int, default=88, help="JPEG DCT quality (default 88)")
    el.add_argument("--alpha", type=float, default=0.105, help="Anscombe shot-noise gain alpha (default 0.105)")
    el.add_argument("--read-sigma", type=float, default=1.22, help="Anscombe read noise sigma in ADU (default 1.22)")
    el.add_argument("--max-frames", type=int, default=0, help="Optional limit on frames to export (0 = all)")
    el.add_argument("--decoder-bin", type=Path)

    mnt = sub.add_parser("mount", help="Mount a .gvid clip or directory of takes as zero-copy virtual CinemaDNG")
    mnt.add_argument("clip", type=Path, help="Input .gvid clip OR directory/card of .gvid takes")
    mnt.add_argument("mountpoint", nargs="?", type=Path, help="Directory (macOS/Linux) or drive letter like Z: (Windows)")
    mnt.add_argument("--backend", choices=("auto", "nfs", "webdav", "winfsp"), default="auto",
                     help="Virtual filesystem backend (default: nfs on macOS/Linux; winfsp or webdav on Windows)")
    mnt.add_argument("--metadata-file", type=Path)
    mnt.add_argument("--recover", action="store_true")
    mnt.add_argument("--cfr-sync", dest="cfr_sync", action="store_true", default=None,
                     help="Pad dropped pts_ns frame gaps with hold frames so audio never drifts")
    mnt.add_argument("--no-cfr-sync", dest="cfr_sync", action="store_false")
    mnt.add_argument("--show-in-finder", action="store_true")
    mnt.add_argument("--cache-frames", type=int, default=16)
    mnt.add_argument("--port", type=int, default=0)
    mnt.add_argument("--serve-only", action="store_true")
    mnt.add_argument("--ready-file", type=Path)
    mnt.add_argument("--render-pipe-bin", type=Path)

    ren = sub.add_parser("render", help="Render a calibrated ProRes 422 HQ .mov from a .gvid clip")
    ren.add_argument("clip", type=Path)
    ren.add_argument("--output", type=Path, required=True)
    ren.add_argument("--look", type=Path, help="Optional gpr.look.v1 JSON (overrides embedded clip look)")
    ren.add_argument("--metadata-file", type=Path)
    ren.add_argument("--audio", type=Path, help="Optional WAV audio file (auto-detected if <clip>.wav exists)")
    ren.add_argument("--no-audio", action="store_true", help="Do not auto-mux companion WAV audio sidecar")
    ren.add_argument("--encoder", choices=("auto", "prores_vt", "prores_ks", "prores_aw", "dnxhr"), default="auto",
                     help="FFmpeg video encoder: 'auto' (VideoToolbox ProRes on macOS, multi-threaded prores_ks on Windows/Linux), 'prores_vt', 'prores_ks', 'prores_aw', or 'dnxhr' (10-bit DNxHR HQX for Windows/Linux Resolve & Kdenlive)")
    ren.add_argument("--demosaic", choices=("ha", "bilinear"), default="ha",
                     help="Demosaic algorithm: 'ha' (Hamilton-Adams edge-directed, default) or 'bilinear'")
    ren.add_argument("--transfer", choices=("auto", "filmic", "logc", "rec709"), default="auto",
                     help="Highlight transfer curve: 'auto' (honors embedded .gvid look, defaults to filmic), 'filmic', 'logc' (ARRI LogC3), or 'rec709'")
    ren.add_argument("--quick-edit", action="store_true",
                     help="1-click ready-to-edit output: forces smooth Filmic highlight recovery + embedded Film Pack into 10-bit ProRes/DNxHR HQX")
    ren.add_argument("--highlight-recovery", choices=("auto", "on", "off"), default="auto",
                     help="Reconstruct single-channel clipped highlights toward neutral white (default 'auto': on for filmic/logc)")
    ren.add_argument("--temporal-denoise", choices=("off", "3f", "5f"), default="off",
                     help="Physics-guided DNG NoiseProfile (51041) Bayer temporal Wiener filter ('off', '3f', or '5f')")
    ren.add_argument("--temporal-strength", type=float, default=1.0,
                     help="Multiplier on DNG NoiseProfile variance threshold for temporal denoising (default 1.0)")
    ren.add_argument("--no-dpc", action="store_true", help="Disable Bayer hot/dead defect-pixel suppression")
    ren.add_argument("--no-shading", action="store_true", help="Disable DNG OpcodeList2 GainMap lens-shading")
    ren.add_argument("--no-ca", action="store_true", help="Disable DNG OpcodeList3 WarpRectilinear lateral-CA correction")
    ren.add_argument("--psf", type=Path, help="Optional gpr.psf_profile.v1 or gpr.camera_profile.v1 JSON for spatially-varying PSF deconvolution")
    ren.add_argument("--psf-iters", type=int, default=3, help="Damped Richardson-Lucy PSF deconvolution iterations (default 3)")
    ren.add_argument("--no-psf", action="store_true", help="Disable PSF deconvolution even if embedded")
    ren.add_argument("--threads", type=int, default=4)
    ren.add_argument("--recover", action="store_true")
    ren.add_argument("--render-pipe-bin", type=Path)
    ren.add_argument("--decoder-bin", type=Path)

    cal = sub.add_parser("calibrate", help="Fit sensor PTC noise curve or flat-field GainMap from BL01 clips")
    csub = cal.add_subparsers(dest="cal_cmd", required=True)
    ca = csub.add_parser("analyze")
    ca.add_argument("clip", nargs="+")
    ca.add_argument("--sample-bits", type=int, default=12)
    ca.add_argument("--black-level", type=float, default=256.0)
    ca.add_argument("--white-level", type=float, default=4095.0)
    ca.add_argument("--sensor-name", default="Custom Sensor")
    ca.add_argument("--decoder-bin", type=Path)
    ca.add_argument("--output", type=Path)
    cd = csub.add_parser("imx477-profile")
    cd.add_argument("--output", type=Path)
    cff = csub.add_parser("flat-field")
    cff.add_argument("clip", type=Path)
    cff.add_argument("--black-level", type=float, default=256.0)
    cff.add_argument("--grid-rows", type=int, default=16)
    cff.add_argument("--grid-cols", type=int, default=16)
    cff.add_argument("--flat-mode", choices=("radial", "raw"), default="radial",
                     help="Symmetric tilt-immune optical fit ('radial', default) or direct integrating-sphere grid ('raw')")
    cff.add_argument("--base-metadata", type=Path)
    cff.add_argument("--decoder-bin", type=Path)
    cff.add_argument("--output", type=Path)

    cdk = csub.add_parser("dark-frame")
    cdk.add_argument("clip", type=Path)
    cdk.add_argument("--high-gain-clip", type=Path)
    cdk.add_argument("--sigma-mult", type=float, default=8.0)
    cdk.add_argument("--min-excess-adu", type=float, default=12.0)
    cdk.add_argument("--base-metadata", type=Path)
    cdk.add_argument("--decoder-bin", type=Path)
    cdk.add_argument("--output", type=Path)

    ccc = csub.add_parser("color-chart")
    ccc.add_argument("--d65-clip", type=Path, required=True)
    ccc.add_argument("--tungsten-clip", type=Path)
    ccc.add_argument("--black-level", default="256.0")
    ccc.add_argument("--grid-box")
    ccc.add_argument("--base-metadata", type=Path)
    ccc.add_argument("--decoder-bin", type=Path)
    ccc.add_argument("--output", type=Path)

    clg = csub.add_parser("lens-geometry")
    clg.add_argument("clip", type=Path)
    clg.add_argument("--black-level", default="256.0")
    clg.add_argument("--base-metadata", type=Path)
    clg.add_argument("--decoder-bin", type=Path)
    clg.add_argument("--output", type=Path)

    cpsf = csub.add_parser("psf")
    cpsf.add_argument("clip", type=Path)
    cpsf.add_argument("--black-level", default="256.0")
    cpsf.add_argument("--aperture", type=float, default=1.4)
    cpsf.add_argument("--kernel-size", type=int, choices=(5, 7), default=7)
    cpsf.add_argument("--decoder-bin", type=Path)
    cpsf.add_argument("--output", type=Path)

    ccp = csub.add_parser("compile-profile")
    ccp.add_argument("--name", default="Custom Cinema Profile")
    ccp.add_argument("--dark", type=Path)
    ccp.add_argument("--flat-field", type=Path)
    ccp.add_argument("--color", type=Path)
    ccp.add_argument("--geometry", type=Path)
    ccp.add_argument("--noise", type=Path)
    ccp.add_argument("--psf", type=Path)
    ccp.add_argument("--base-metadata", type=Path)
    ccp.add_argument("--output", type=Path)

    ing = sub.add_parser("ingest", help="Batch-ingest a CinemaDNG (.dng folder) into a single calibrated .gvid clip")
    ing.add_argument("dng_dir", type=Path, help="Folder containing CinemaDNG .dng sequence")
    ing.add_argument("--output", type=Path, required=True)
    ing.add_argument("--codec", choices=("an03", "an02", "an01", "bl01", "vc5"), default="an03")
    ing.add_argument("--quality", type=int, choices=range(6), default=4)
    ing.add_argument("--fps", type=int, default=24)
    ing.add_argument("--max-frames", type=int, default=0, help="Optional limit on number of frames to ingest (0 = all)")
    ing.add_argument("--step-sigma", type=float, default=0.75, help="AN01/AN02/AN03 quantization step in noise sigma units (default 0.75)")
    ing.add_argument("--caq", choices=("off", "medium", "high"), default="off", help="AN03 Component-Aware Quantization (high = quarter-res 4:2:0 chroma)")
    ing.add_argument("--noise-read-sigma", type=float, default=None, help="Override read noise std (ADU); auto-estimated if omitted")
    ing.add_argument("--noise-alpha", type=float, default=None, help="Override shot-noise gain (ADU/e-)")
    ing.add_argument("--no-auto-noise", action="store_true", help="Disable automatic temporal noise estimation from frames 0 & 1")
    ing.add_argument("--look", type=Path, help="Optional gpr.look.v1 JSON to embed")
    ing.add_argument("--capture-bin", type=Path)

    args = p.parse_args()
    if args.cmd == "render" and getattr(args, "quick_edit", False):
        args.transfer = "filmic"
        args.highlight_recovery = "on"
    {
        "record": cmd_record,
        "live": cmd_live,
        "ingest": cmd_ingest,
        "inspect": cmd_inspect,
        "recover": cmd_recover,
        "export": cmd_export,
        "export-lossy-dng": cmd_export_lossy_dng,
        "mount": cmd_mount,
        "render": cmd_render,
        "calibrate": cmd_calibrate,
    }[args.cmd](args)


if __name__ == "__main__":
    main()
