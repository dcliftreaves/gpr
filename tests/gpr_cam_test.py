#!/usr/bin/env python3
"""End-to-end tests for tools/gpr_cam.py:
- record (AN01 + look), inspect (AMF), recover (power-cut), export (DNG), render (C++ gpr_render_pipe + synced WAV)
- BGGR (Raspberry Pi 5 IMX477 CFA) render
- calibrate analyze (temporal PTC Poisson-Gaussian noise curve fit)
- mount (zero-copy Virtual CinemaDNG archive + NFSv3 RPC wire protocol + live OS mount on macOS)
"""
import argparse
import json
import math
from pathlib import Path
import platform
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import wave

import numpy as np
import tifffile

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
import gpr_cam
import gpr_mount
import stock_look
from raw_media_test import metadata


class GprCamTest(unittest.TestCase):
    def test_record_inspect_recover_export_and_fast_render_with_audio(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 128, 96, 12
            rng = np.random.default_rng(2026)
            raw_arr = rng.integers(256, 3800, size=(h, w), dtype=np.uint16)
            raw_path = root / "frame.raw"
            raw_arr.tofile(raw_path)
            meta_path = root / "cal.json"
            meta_path.write_text(json.dumps(metadata(width=w, height=h, bits=bits)))

            look = stock_look.default_look("cam-cli-test-look", exposure_ev=0.25)
            look_path = root / "look.json"
            look_path.write_text(json.dumps(look))

            clip = root / "shot.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw_path), "--source-metadata", str(meta_path),
                "--output", str(clip), "--width", str(w), "--height", str(h),
                "--cfa", "RGGB", "--sample-bits", str(bits),
                "--codec", "an01", "--frames", "4", "--fps", "24",
                "--workspace-mib", "0", "--look", str(look_path),
                "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)

            # 1. Inspect + export embedded ACES AMF look
            amf = root / "shot.amf"
            insp = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "inspect", str(clip),
                "--export-amf", str(amf),
            ], check=True, capture_output=True, text=True)
            info = json.loads(insp.stdout)
            self.assertEqual(info["header"]["codec"], "bayer_anscombe")
            self.assertEqual(info["frame_count"], 4)
            self.assertTrue(info["end_marker_verified"])
            self.assertEqual(stock_look.recipe_sha256(stock_look.from_amf_xml(amf.read_text())),
                             stock_look.recipe_sha256(look))

            # 2. Simulate mid-shot power cut
            broken = root / "broken.gvid"
            broken.write_bytes(clip.read_bytes()[:-60])
            recovered = root / "recovered.gvid"
            rec_out = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "recover", str(broken), str(recovered),
            ], check=True, capture_output=True, text=True)
            rec_info = json.loads(rec_out.stdout)
            self.assertGreaterEqual(rec_info["recovered_frames"], 3)
            self.assertFalse(rec_info["source_was_complete"])

            insp2 = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "inspect", str(recovered),
            ], check=True, capture_output=True, text=True)
            info2 = json.loads(insp2.stdout)
            self.assertTrue(info2["end_marker_verified"])

            # 3. Export calibrated editable DNGs
            dng_dir = root / "dngs"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "export", str(recovered),
                "--out-dir", str(dng_dir), "--decoder-bin", str(args.decoder),
            ], check=True, capture_output=True, text=True)
            dng0 = tifffile.imread(dng_dir / "000000.dng")
            self.assertEqual(dng0.shape, (h, w))

            # 4. Fast C++ gpr_render_pipe -> FFmpeg ProRes 422 HQ + synchronized WAV audio sidecar
            if shutil.which("ffmpeg"):
                wav_path = Path(str(recovered) + ".wav")
                with wave.open(str(wav_path), "wb") as wf:
                    wf.setnchannels(2)
                    wf.setsampwidth(2)
                    wf.setframerate(48000)
                    wf.writeframes(np.zeros(48000 // 4 * 2, dtype=np.int16).tobytes())

                mov = root / "shot.mov"
                ren_out = subprocess.run([
                    sys.executable, str(TOOLS / "gpr_cam.py"), "render", str(recovered),
                    "--output", str(mov),
                    "--render-pipe-bin", str(args.render_pipe),
                    "--decoder-bin", str(args.decoder),
                ], check=True, capture_output=True, text=True)
                ren_info = json.loads(ren_out.stdout)
                self.assertEqual(ren_info["engine"], "gpr_render_pipe_cpp")
                self.assertEqual(ren_info["look_name"], "cam-cli-test-look")
                self.assertTrue(ren_info["audio_muxed"])
                self.assertTrue(mov.is_file() and mov.stat().st_size > 1000)

    def test_bggr_imx477_cfa_render(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 128, 96, 12
            raw_arr = np.full((h, w), 1024, dtype=np.uint16)
            raw_arr[0::2, 0::2] = 700
            raw_arr[1::2, 1::2] = 530
            raw_path = root / "bggr.raw"
            raw_arr.tofile(raw_path)
            meta_path = root / "bggr_cal.json"
            meta_path.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))

            clip = root / "bggr.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw_path), "--source-metadata", str(meta_path),
                "--output", str(clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "2", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)

            if shutil.which("ffmpeg"):
                mov = root / "bggr.mov"
                ren_out = subprocess.run([
                    sys.executable, str(TOOLS / "gpr_cam.py"), "render", str(clip),
                    "--output", str(mov),
                    "--render-pipe-bin", str(args.render_pipe),
                    "--decoder-bin", str(args.decoder),
                ], check=True, capture_output=True, text=True)
                ren_info = json.loads(ren_out.stdout)
                self.assertEqual(ren_info["codec"], "bayer_lossless")
                self.assertEqual(ren_info["frames"], 2)
                self.assertTrue(mov.is_file() and mov.stat().st_size > 1000)

    def test_sensor_ptc_noise_calibration(self):
        """Verify temporal pair-difference PTC calibrator recovers Poisson-Gaussian gain_alpha."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 256, 192, 12
            rng = np.random.default_rng(477)
            # Horizontal ramp from 0..2400 ADU above black=256
            ramp = np.linspace(0.0, 2400.0, w, dtype=np.float64)[None, :].repeat(h, axis=0)
            meta_path = root / "cal.json"
            meta_path.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))

            specs = []
            true_alpha_1x = 0.20
            for gain in (1.0, 4.0):
                alpha = true_alpha_1x * gain
                rsig = 1.0 + 0.3 * gain
                # Build 4 distinct noisy frames packed sequentially? gpr_capture_app repeats 1 input file unless
                # we test analyze_pair_sequence + CLI via a multi-frame GVID! Let's write a 3-frame BL01 GVID via stock_video/gpr_capture_app or Python:
                frames = []
                for _ in range(3):
                    photons = rng.poisson(np.maximum(ramp / alpha, 0.0))
                    noisy = np.clip(np.round(256.0 + photons * alpha + rng.normal(0.0, rsig, size=(h, w))), 0, 4095).astype(np.uint16)
                    frames.append(noisy)
                import gpr_calibrate_sensor
                fit = gpr_calibrate_sensor.analyze_pair_sequence([f.astype(np.float64) for f in frames], 256.0, 4095.0)
                self.assertAlmostEqual(fit["alpha_adu_per_e"], alpha, delta=alpha * 0.15)
                fit["gain"] = gain
                specs.append(fit)

            model = gpr_calibrate_sensor.fit_linear_gain_model(specs)
            self.assertAlmostEqual(model["alpha_per_unit_gain"], true_alpha_1x, delta=0.03)

            prof_out = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "imx477-profile",
            ], check=True, capture_output=True, text=True)
            prof = json.loads(prof_out.stdout)
            self.assertEqual(prof["schema"], "gpr.sensor_noise.v1")
            self.assertIn("binned_2x2", prof["modes"])

    def test_virtual_cinemadng_mount_zero_copy(self):
        """Verify VirtualCinemaDngArchive header-only reads, byte-exact DNG slices, NFSv3 RPC, and OS mount."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 128, 96, 12
            rng = np.random.default_rng(99)
            raw_arr = rng.integers(256, 3900, size=(h, w), dtype=np.uint16)
            raw_path = root / "f.raw"
            raw_arr.tofile(raw_path)
            meta_path = root / "cal.json"
            meta_path.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))
            look_path = root / "look.json"
            look_path.write_text(json.dumps(stock_look.default_look("mount-look", exposure_ev=0.1)))

            clip = root / "mount_test.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw_path), "--source-metadata", str(meta_path),
                "--output", str(clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "3", "--fps", "24",
                "--workspace-mib", "0", "--look", str(look_path),
                "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)

            exp_dir = root / "exported"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "export", str(clip),
                "--out-dir", str(exp_dir), "--decoder-bin", str(args.decoder),
            ], check=True, capture_output=True, text=True)
            ref_dng_bytes = (exp_dir / "000000.dng").read_bytes()

            arc = gpr_mount.VirtualCinemaDngArchive(clip, args.render_pipe, cache_frames=2)
            self.assertIn("000000.dng", arc.by_name)
            self.assertIn("clip.amf", arc.by_name)
            self.assertIn("manifest.json", arc.by_name)

            # Reading only the first 128 bytes (TIFF header) must NOT trigger any pixel decode!
            hdr_slice = arc.read_entry_slice(arc.by_name["000000.dng"], 0, 128)
            self.assertEqual(hdr_slice, ref_dng_bytes[:128])
            self.assertEqual(arc._decode_stats["pixel_decodes"], 0)

            # Reading the full virtual DNG must match `gpr_cam.py export` byte-for-byte!
            full_virtual = arc.read_entry_slice(arc.by_name["000000.dng"], 0, len(ref_dng_bytes) + 100)
            self.assertEqual(full_virtual, ref_dng_bytes)
            self.assertEqual(arc._decode_stats["pixel_decodes"], 1)

            # Second read hits RAM LRU cache
            _ = arc.read_entry_slice(arc.by_name["000000.dng"], 500, 4096)
            self.assertEqual(arc._decode_stats["cache_hits"], 1)

            # Test live NFSv3 RPC server wire protocol (MOUNT3 MNT + NFS3 LOOKUP & READ)
            srv = gpr_mount.Nfs3LoopbackServer(("127.0.0.1", 0), arc)
            port = srv.server_address[1]
            th = threading.Thread(target=srv.serve_forever, daemon=True)
            th.start()
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=5) as sock:
                    def rpc_call(xid, prog, vers, proc, payload=b""):
                        msg = struct.pack(">IIIIIIIIII", xid, 0, 2, prog, vers, proc, 0, 0, 0, 0) + payload
                        sock.sendall(struct.pack(">I", 0x80000000 | len(msg)) + msg)
                        rh = sock.recv(4)
                        (rlen,) = struct.unpack(">I", rh)
                        rlen &= 0x7FFFFFFF
                        buf = b""
                        while len(buf) < rlen:
                            buf += sock.recv(rlen - len(buf))
                        return buf[24:]

                    mnt_rep = rpc_call(1, 100005, 3, 1, gpr_mount.xdr_str("/"))
                    self.assertEqual(struct.unpack_from(">I", mnt_rep, 0)[0], 0)
                    lkp_rep = rpc_call(2, 100003, 3, 3, gpr_mount.xdr_opaque(gpr_mount.ROOT_FH) + gpr_mount.xdr_str("000000.dng"))
                    self.assertEqual(struct.unpack_from(">I", lkp_rep, 0)[0], 0)

                # On macOS where unprivileged /sbin/mount_nfs works without sudo, test actual kernel VFS mount!
                if platform.system() == "Darwin" and Path("/sbin/mount_nfs").is_file():
                    mnt_dir = root / "mnt_dng"
                    gpr_mount.os_mount_nfs(port, mnt_dir)
                    try:
                        mounted_files = sorted(p.name for p in mnt_dir.iterdir())
                        self.assertIn("000000.dng", mounted_files)
                        self.assertIn("clip.amf", mounted_files)
                        man_data = json.loads((mnt_dir / "manifest.json").read_text())
                        self.assertEqual(man_data["frames"], 3)
                        self.assertEqual((mnt_dir / "000000.dng").read_bytes(), ref_dng_bytes)
                        arr = tifffile.imread(mnt_dir / "000000.dng")
                        np.testing.assert_array_equal(arr, raw_arr)
                    finally:
                        gpr_mount.os_unmount(mnt_dir)
            finally:
                srv.shutdown()
                srv.server_close()

    def test_an02_wavelet_anscombe_end_to_end(self):
        """Verify AN02 (Wavelet + Anscombe) record -> inspect -> recover -> export -> virtual mount -> ProRes render."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Use 132x100 so per-CFA planes are 66x50 -> level-1 odd 33x25, exercising odd-dimension 5/3 lifting!
            w, h, bits = 132, 100, 12
            rng = np.random.default_rng(42)
            yy, xx = np.mgrid[0:h, 0:w]
            clean = 256.0 + 1800.0 * (xx / float(w)) + 700.0 * (yy / float(h))
            noisy = np.clip(np.round(clean + rng.normal(0.0, 12.0, size=(h, w))), 0, 4095).astype(np.uint16)
            raw_path = root / "an02.raw"
            noisy.tofile(raw_path)
            meta_path = root / "cal.json"
            meta_path.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))

            clip_an01 = root / "shot_an01.gvid"
            clip_an02 = root / "shot_an02.gvid"
            for codec, dst_clip in (("an01", clip_an01), ("an02", clip_an02)):
                subprocess.run([
                    sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                    "--input", str(raw_path), "--source-metadata", str(meta_path),
                    "--output", str(dst_clip), "--width", str(w), "--height", str(h),
                    "--cfa", "BGGR", "--sample-bits", str(bits),
                    "--codec", codec, "--frames", "3", "--fps", "24",
                    "--workspace-mib", "0", "--capture-bin", str(args.capture),
                ], check=True, capture_output=True, text=True)

            # AN02 must compress substantially smaller than AN01 on photon-noisy smooth gradients
            self.assertLess(clip_an02.stat().st_size, clip_an01.stat().st_size * 0.75)

            insp = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "inspect", str(clip_an02),
            ], check=True, capture_output=True, text=True)
            info = json.loads(insp.stdout)
            self.assertEqual(info["header"]["codec"], "bayer_anscombe_wavelet")
            self.assertEqual(info["frame_count"], 3)
            self.assertTrue(info["end_marker_verified"])

            # Power-cut recover (truncate into final frame payload)
            broken = root / "broken_an02.gvid"
            broken.write_bytes(clip_an02.read_bytes()[:-500])
            rec_clip = root / "recovered_an02.gvid"
            rec_res = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "recover", str(broken), str(rec_clip),
            ], check=True, capture_output=True, text=True)
            rec_json = json.loads(rec_res.stdout)
            self.assertFalse(rec_json["source_was_complete"])
            self.assertGreaterEqual(rec_json["recovered_frames"], 2)

            # Export DNG + verify VirtualCinemaDngArchive matches byte-for-byte
            exp_dir = root / "exp_an02"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "export", str(clip_an02),
                "--out-dir", str(exp_dir), "--decoder-bin", str(args.decoder),
            ], check=True, capture_output=True, text=True)
            dng0_bytes = (exp_dir / "000000.dng").read_bytes()
            dng0_arr = tifffile.imread(exp_dir / "000000.dng")
            self.assertEqual(dng0_arr.shape, (h, w))
            self.assertLess(abs(float(dng0_arr.mean()) - float(clean.mean())), 15.0)

            arc = gpr_mount.VirtualCinemaDngArchive(clip_an02, args.render_pipe, cache_frames=2)
            self.assertEqual(arc.read_entry_slice(arc.by_name["000000.dng"], 0, len(dng0_bytes) + 64), dng0_bytes)

            if shutil.which("ffmpeg"):
                mov = root / "an02.mov"
                ren_out = subprocess.run([
                    sys.executable, str(TOOLS / "gpr_cam.py"), "render", str(clip_an02),
                    "--output", str(mov),
                    "--render-pipe-bin", str(args.render_pipe),
                    "--decoder-bin", str(args.decoder),
                ], check=True, capture_output=True, text=True)
                ren_info = json.loads(ren_out.stdout)
                self.assertEqual(ren_info["codec"], "bayer_anscombe_wavelet")
                self.assertEqual(ren_info["demosaic"], "ha")
                self.assertTrue(ren_info["defect_pixel_correction"])
                self.assertTrue(mov.is_file() and mov.stat().st_size > 1000)

    def test_defect_pixel_suppression_dpc(self):
        """Verify --dpc on heals isolated dead (0) and hot (4095) Bayer pixels while --dpc off leaves spikes."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 64, 48, 12
            raw_arr = np.full((h, w), 1200, dtype=np.uint16)
            raw_arr[20, 20] = 0      # isolated dead pixel on B phase
            raw_arr[29, 41] = 4095   # isolated hot pixel on R phase
            raw_path = root / "dpc.raw"
            raw_arr.tofile(raw_path)
            meta_path = root / "cal.json"
            meta_path.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))

            clip = root / "dpc.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw_path), "--source-metadata", str(meta_path),
                "--output", str(clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "1", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)

            spec_path = root / "neutral_spec.txt"
            spec_path.write_text(
                "LOOK 0.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 1.0 1.0 1.0 0.0 0.0 0\n"
                "FRAME 256.0 4095.0 1.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 0.0 0.0 0.0 1.0\n"
            )

            def render_rgb48(dpc_flag: str):
                out_raw = root / f"out_{dpc_flag}.rgb48"
                subprocess.run([
                    str(args.render_pipe), "--clip", str(clip),
                    "--spec", str(spec_path), "--demosaic", "ha",
                    "--dpc", dpc_flag, "--output-raw", str(out_raw),
                ], check=True, capture_output=True)
                return np.fromfile(out_raw, dtype="<u2").reshape(h, w, 3).astype(np.float64)

            rgb_off = render_rgb48("off")
            rgb_on = render_rgb48("on")
            med_val = float(np.median(rgb_on))
            self.assertGreater(np.max(np.abs(rgb_off - med_val)), 20000.0)
            self.assertLess(np.max(np.abs(rgb_on - med_val)), 64.0)

    def test_hamilton_adams_vs_bilinear_demosaic(self):
        """Verify --demosaic ha suppresses false-color zippering on sharp high-contrast achromatic edges vs bilinear."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 128, 96, 12
            # Sharp achromatic vertical & horizontal step bars (pure neutral grey: true R == G == B everywhere)
            yy, xx = np.mgrid[0:h, 0:w]
            bars_v = ((xx // 6) % 2 == 0)
            bars_h = ((yy // 6) % 2 == 0)
            # Left half has sharp vertical bars, right half has sharp horizontal bars
            pattern = np.where(xx < (w // 2), bars_v, bars_h)
            raw_arr = np.where(pattern, 3200, 700).astype(np.uint16)
            raw_path = root / "bars.raw"
            raw_arr.tofile(raw_path)
            meta_path = root / "cal.json"
            meta_path.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))

            clip = root / "bars.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw_path), "--source-metadata", str(meta_path),
                "--output", str(clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "1", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)

            spec_path = root / "neutral_spec.txt"
            spec_path.write_text(
                "LOOK 0.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 1.0 1.0 1.0 0.0 0.0 0\n"
                "FRAME 256.0 4095.0 1.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 0.0 0.0 0.0 1.0\n"
            )

            def render_mode(mode: str):
                out_raw = root / f"bars_{mode}.rgb48"
                subprocess.run([
                    str(args.render_pipe), "--clip", str(clip),
                    "--spec", str(spec_path), "--demosaic", mode,
                    "--dpc", "on", "--output-raw", str(out_raw),
                ], check=True, capture_output=True)
                # Exclude 4px border and 4px center seam between vertical & horizontal test halves
                rgb = np.fromfile(out_raw, dtype="<u2").reshape(h, w, 3).astype(np.float64) / 65535.0
                mask = np.ones((h, w), dtype=bool)
                mask[:4, :] = mask[-4:, :] = mask[:, :4] = mask[:, -4:] = False
                mask[:, (w // 2 - 4):(w // 2 + 4)] = False
                chroma_err = np.abs(rgb[:, :, 0] - rgb[:, :, 1]) + np.abs(rgb[:, :, 2] - rgb[:, :, 1])
                return float(chroma_err[mask].mean())

            err_bilinear = render_mode("bilinear")
            err_ha = render_mode("ha")
            # Hamilton-Adams directional color-difference interpolation dramatically reduces false-color fringing!
            self.assertGreater(err_bilinear, 0.03)
            self.assertLess(err_ha, err_bilinear * 0.35)

    def test_flat_field_gain_map_calibration_and_render(self):
        """Verify `gpr_cam.py calibrate flat-field` packs DNG OpcodeList2 GainMap (tag 51009) and flattens vignette."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 128, 96, 12
            yy, xx = np.mgrid[0:h, 0:w]
            ny = (yy - (h - 1) * 0.5) / ((h - 1) * 0.5)
            nx = (xx - (w - 1) * 0.5) / ((w - 1) * 0.5)
            r2 = (nx * nx + ny * ny) / 2.0  # 0 at center, 1 at corners
            falloff = 1.0 - 0.45 * r2       # corners drop to 0.55x of center signal!
            raw_arr = np.clip(np.round(256.0 + 2200.0 * falloff), 0, 4095).astype(np.uint16)
            raw_path = root / "vignette.raw"
            raw_arr.tofile(raw_path)

            base_meta = metadata(width=w, height=h, bits=bits, cfa="BGGR")
            base_meta_path = root / "base_cal.json"
            base_meta_path.write_text(json.dumps(base_meta))

            ff_clip = root / "flat_field.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw_path), "--source-metadata", str(base_meta_path),
                "--output", str(ff_clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "2", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)

            # Verify both standalone report and --base-metadata patching
            standalone_res = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "flat-field",
                str(ff_clip), "--grid-rows", "12", "--grid-cols", "16",
                "--decoder-bin", str(args.decoder),
            ], check=True, capture_output=True, text=True)
            self.assertEqual(json.loads(standalone_res.stdout)["schema"], "gpr.flat_field_gain_map.v1")

            patched_meta_path = root / "shaded_cal.json"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "flat-field",
                str(ff_clip), "--grid-rows", "12", "--grid-cols", "16",
                "--base-metadata", str(base_meta_path),
                "--output", str(patched_meta_path),
                "--decoder-bin", str(args.decoder),
            ], check=True, capture_output=True, text=True)

            patched_meta = json.loads(patched_meta_path.read_text())
            self.assertIn(51009, {t["code"] for t in patched_meta["image"]})
            parsed_maps = gpr_cam._parse_dng_gain_maps(patched_meta)
            self.assertEqual(len(parsed_maps), 4)

            shaded_clip = root / "shaded_shot.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw_path), "--source-metadata", str(patched_meta_path),
                "--output", str(shaded_clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "1", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)

            def inv_rec709(v):
                return np.where(v < 0.081, v / 4.5, np.power((v + 0.099) / 1.099, 1.0 / 0.45))

            def measure_corner_to_center(with_gainmap: bool):
                spec_lines = [
                    "LOOK 0.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 1.0 1.0 1.0 0.0 0.0 0",
                    "FRAME 256.0 4095.0 1.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 0.0 0.0 0.0 1.0",
                ]
                if with_gainmap:
                    for ph, gr, gc, gvals in parsed_maps:
                        spec_lines.insert(1, f"GAINMAP {ph} {gr} {gc} " + " ".join(f"{x:.6f}" for x in gvals))
                sp = root / f"spec_{int(with_gainmap)}.txt"
                sp.write_text("\n".join(spec_lines) + "\n")
                out_raw = root / f"vig_{int(with_gainmap)}.rgb48"
                subprocess.run([
                    str(args.render_pipe), "--clip", str(shaded_clip),
                    "--spec", str(sp), "--demosaic", "ha",
                    "--output-raw", str(out_raw),
                ], check=True, capture_output=True)
                rgb = np.fromfile(out_raw, dtype="<u2").reshape(h, w, 3).astype(np.float64) / 65535.0
                lin_g = inv_rec709(rgb[:, :, 1])
                center = float(lin_g[h // 2 - 4:h // 2 + 4, w // 2 - 4:w // 2 + 4].mean())
                corners = float(np.mean([
                    lin_g[2:8, 2:8].mean(), lin_g[2:8, -8:-2].mean(),
                    lin_g[-8:-2, 2:8].mean(), lin_g[-8:-2, -8:-2].mean(),
                ]))
                return corners / center

            ratio_unshaded = measure_corner_to_center(False)
            ratio_shaded = measure_corner_to_center(True)
            self.assertLess(ratio_unshaded, 0.65)
            self.assertAlmostEqual(ratio_shaded, 1.0, delta=0.03)

    def test_whole_reel_virtual_mount_and_cfr_drop_padding(self):
        """Verify Whole-Reel multi-take virtual CinemaDNG mounting and pts_ns dropped-frame CFR padding."""
        import zlib
        import stock_video
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            reel_dir = root / "takes"
            reel_dir.mkdir()
            w, h, bits = 64, 48, 12
            raw0 = np.full((h, w), 900, dtype=np.uint16)
            raw1 = np.full((h, w), 1800, dtype=np.uint16)
            raw0_p, raw1_p = root / "r0.raw", root / "r1.raw"
            raw0.tofile(raw0_p)
            raw1.tofile(raw1_p)
            meta_p = root / "cal.json"
            meta_p.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))

            take1 = reel_dir / "take_001.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw0_p), "--source-metadata", str(meta_p),
                "--output", str(take1), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "2", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)
            Path(str(take1) + ".wav").write_bytes(b"RIFF\x24\x00\x00\x00WAVE")

            # Build take_002 with a 3-frame pts_ns jump (simulating 2 dropped sensor frames at 24fps!)
            base2 = root / "base2.gvid"
            subprocess.run([
                str(args.capture), "--input", str(raw0_p), "--input", str(raw1_p),
                "--source-metadata", str(meta_p), "--source-metadata", str(meta_p),
                "--output", str(base2), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "2", "--fps-num", "24", "--fps-den", "1",
                "--workspace-mib", "0",
            ], check=True, capture_output=True, text=True)

            with base2.open("rb") as bf:
                bhdr = stock_video.read_header(bf)
                brecs = list(stock_video.records(bf, bhdr))
                bf.seek(0)
                raw_hdr_bytes = bf.read(64 + bhdr["_metadata_size"])

            take2 = reel_dir / "take_002.gvid"
            period_ns = 1_000_000_000 // 24
            pts_list = [100_000_000, 100_000_000 + 3 * period_ns]  # 2 missing frames between 0 and 1!
            crc = zlib.crc32(raw_hdr_bytes)
            tot_pay = 0
            with take2.open("wb") as out:
                out.write(raw_hdr_bytes)
                for idx, (fr, pts_val) in enumerate(zip(brecs, pts_list)):
                    fm_b = json.dumps(fr["metadata"], separators=(",", ":")).encode("utf-8")
                    pay = fr["payload"]
                    pcrc, mcrc = zlib.crc32(pay), zlib.crc32(fm_b)
                    fpfx = struct.pack("<4sIQQQIII", b"FRM3", 48, idx, pts_val, len(pay), len(fm_b), pcrc, mcrc)
                    fhdr = fpfx + struct.pack("<I", zlib.crc32(fpfx))
                    out.write(fhdr); out.write(fm_b); out.write(pay)
                    crc = stock_video.crc32_combine(zlib.crc32(fm_b, zlib.crc32(fhdr, crc)), pcrc, len(pay))
                    tot_pay += len(pay)
                epfx = struct.pack("<4sIQQQI", b"END3", 48, 2, pts_list[-1], tot_pay, crc)
                out.write(epfx + struct.pack("<I8s", zlib.crc32(epfx), bytes(8)))

            reel = gpr_mount.VirtualCinemaDngReel(reel_dir, args.render_pipe, pad_drops=True)
            self.assertEqual(len(reel.subdirs), 2)
            arc2 = reel.subdirs[1]["archive"]
            self.assertEqual(arc2.source_frame_count, 2)
            self.assertEqual(arc2.padded_dropped_frames, 2)
            self.assertEqual(len(arc2.frames), 4)

            srv = gpr_mount.Nfs3LoopbackServer(("127.0.0.1", 0), reel)
            port = srv.server_address[1]
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            try:
                if platform.system() == "Darwin" and Path("/sbin/mount_nfs").is_file():
                    mnt_dir = root / "mnt_reel"
                    gpr_mount.os_mount_nfs(port, mnt_dir)
                    try:
                        top_names = sorted(p.name for p in mnt_dir.iterdir())
                        self.assertEqual(top_names, ["reel_manifest.json", "take_001", "take_002"])
                        rm = json.loads((mnt_dir / "reel_manifest.json").read_text())
                        self.assertEqual(rm["take_count"], 2)
                        self.assertIn("take_001.wav", [p.name for p in (mnt_dir / "take_001").iterdir()])
                        t2_files = sorted(p.name for p in (mnt_dir / "take_002").iterdir() if p.suffix == ".dng")
                        self.assertEqual(t2_files, ["000000.dng", "000001.dng", "000002.dng", "000003.dng"])
                        # Frame 0, 1, 2 are frame 0 + its 2 hold-frames (900 ADU); frame 3 is frame 1 (1800 ADU)
                        np.testing.assert_array_equal(tifffile.imread(mnt_dir / "take_002" / "000001.dng"), raw0)
                        np.testing.assert_array_equal(tifffile.imread(mnt_dir / "take_002" / "000002.dng"), raw0)
                        np.testing.assert_array_equal(tifffile.imread(mnt_dir / "take_002" / "000003.dng"), raw1)
                    finally:
                        gpr_mount.os_unmount(mnt_dir)
            finally:
                srv.shutdown()
                srv.server_close()

    def test_dark_color_geometry_and_compiled_camera_profile(self):
        """Verify dark-frame (51008), dual-illuminant color-chart (50721/50722/50964/50965), lens-geometry (51022), and compile-profile."""
        import gpr_calibrate_sensor
        import raw_media
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 160, 120, 12
            base_meta_p = root / "base_meta.json"
            base_meta_p.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))

            # 1. Dark clip with 2 persistent hot pixels
            rng = np.random.default_rng(16)
            dark_inputs = []
            for fi in range(3):
                df = np.clip(np.round(256.0 + rng.normal(0.0, 1.1, size=(h, w))), 0, 4095).astype(np.uint16)
                df[22, 34] = 980
                df[71, 105] = 1650
                p = root / f"dk_{fi}.raw"
                df.tofile(p)
                dark_inputs.append(p)
            dark_clip = root / "dark.gvid"
            subprocess.run([
                str(args.capture),
                *sum([["--input", str(p)] for p in dark_inputs], []),
                *sum([["--source-metadata", str(base_meta_p)] for _ in dark_inputs], []),
                "--output", str(dark_clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "3", "--fps-num", "24", "--fps-den", "1", "--workspace-mib", "0",
            ], check=True, capture_output=True)

            dark_json = root / "dark.json"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "dark-frame",
                str(dark_clip), "--decoder-bin", str(args.decoder), "--output", str(dark_json),
            ], check=True, capture_output=True)
            dk = json.loads(dark_json.read_text())
            self.assertEqual(dk["defect_count"], 2)
            self.assertEqual(dk["defect_coords"], [[22, 34], [71, 105]])

            # 2. Dual-Illuminant 24-patch ColorChecker clips (D65 + Tungsten) with 4 corner fiducials
            xyz_to_srgb = np.array([
                [ 3.1338561, -1.6168667, -0.4906146],
                [-0.9787684,  1.9161415,  0.0334540],
                [ 0.0719453, -0.2289914,  1.4052427],
            ], dtype=np.float64)
            cc_xyz = np.array(gpr_calibrate_sensor.COLORCHECKER_24_XYZ_D50, dtype=np.float64)
            cc_rgb = np.clip(cc_xyz @ xyz_to_srgb.T, 0.01, 0.95)

            def make_cc_clip(wb_gains, out_clip):
                img_rgb = np.full((h, w, 3), 0.02, dtype=np.float64)
                gx0, gy0, gw, gh = 28, 22, 104, 76
                for idx in range(24):
                    r, c = divmod(idx, 6)
                    x0 = int(round(gx0 + c * gw / 6.0)) + 2
                    x1 = int(round(gx0 + (c + 1) * gw / 6.0)) - 2
                    y0 = int(round(gy0 + r * gh / 4.0)) + 2
                    y1 = int(round(gy0 + (r + 1) * gh / 4.0)) - 2
                    img_rgb[y0:y1, x0:x1] = cc_rgb[idx] * wb_gains
                for fu in (-0.08, 1.08):
                    for fv in (-0.10, 1.10):
                        cx, cy = int(round(gx0 + fu * gw)), int(round(gy0 + fv * gh))
                        img_rgb[cy - 3:cy + 3, cx - 3:cx + 3] = 0.98 * wb_gains
                img_rgb = img_rgb / max(1.0, float(img_rgb.max())) * 2800.0
                bayer = np.zeros((h, w), dtype=np.uint16)
                bayer[0::2, 0::2] = np.clip(np.round(256.0 + img_rgb[0::2, 0::2, 2]), 0, 4095)
                bayer[0::2, 1::2] = np.clip(np.round(256.0 + img_rgb[0::2, 1::2, 1]), 0, 4095)
                bayer[1::2, 0::2] = np.clip(np.round(256.0 + img_rgb[1::2, 0::2, 1]), 0, 4095)
                bayer[1::2, 1::2] = np.clip(np.round(256.0 + img_rgb[1::2, 1::2, 0]), 0, 4095)
                rp = root / (out_clip.stem + ".raw")
                bayer.tofile(rp)
                subprocess.run([
                    sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                    "--input", str(rp), "--source-metadata", str(base_meta_p),
                    "--output", str(out_clip), "--width", str(w), "--height", str(h),
                    "--cfa", "BGGR", "--sample-bits", str(bits),
                    "--codec", "bl01", "--frames", "2", "--fps", "24",
                    "--workspace-mib", "0", "--capture-bin", str(args.capture),
                ], check=True, capture_output=True)

            d65_clip = root / "cc_d65.gvid"
            stdA_clip = root / "cc_stdA.gvid"
            make_cc_clip(np.array([0.48, 1.0, 0.72]), d65_clip)
            make_cc_clip(np.array([0.85, 1.0, 0.35]), stdA_clip)

            color_json = root / "color.json"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "color-chart",
                "--d65-clip", str(d65_clip), "--tungsten-clip", str(stdA_clip),
                "--decoder-bin", str(args.decoder), "--output", str(color_json),
            ], check=True, capture_output=True)
            cl = json.loads(color_json.read_text())
            self.assertTrue(cl["dual_illuminant"])
            self.assertLess(cl["d65_fit"]["mean_delta_e_ab_calibrated"], 1.5)
            fm2 = np.array(cl["forward_matrix_2"]).reshape(3, 3)
            np.testing.assert_allclose(fm2 @ np.ones(3), np.array(gpr_calibrate_sensor.D50_XYZ), atol=1e-4)

            # 3. Checkerboard geometry + unified compile-profile -> patch metadata & render!
            yy, xx = np.mgrid[0:h, 0:w]
            chk = np.where(((xx // 16 + yy // 16) % 2 == 0), 3000, 450).astype(np.uint16)
            chk_raw = root / "chk.raw"
            chk.tofile(chk_raw)
            chk_clip = root / "chk.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(chk_raw), "--source-metadata", str(base_meta_p),
                "--output", str(chk_clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "2", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True)
            geom_json = root / "geom.json"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "lens-geometry",
                str(chk_clip), "--decoder-bin", str(args.decoder), "--output", str(geom_json),
            ], check=True, capture_output=True)

            prof_json = root / "profile.json"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "compile-profile",
                "--name", "Test Profile", "--dark", str(dark_json),
                "--color", str(color_json), "--geometry", str(geom_json),
                "--output", str(prof_json),
            ], check=True, capture_output=True)
            prof = json.loads(prof_json.read_text())
            self.assertEqual(prof["schema"], "gpr.camera_profile.v1")

            patched_meta_p = root / "full_cal_meta.json"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "compile-profile",
                "--dark", str(dark_json), "--color", str(color_json), "--geometry", str(geom_json),
                "--base-metadata", str(base_meta_p), "--output", str(patched_meta_p),
            ], check=True, capture_output=True)
            pmeta = json.loads(patched_meta_p.read_text())
            raw_media.validate(pmeta)
            codes = {t["code"] for t in pmeta["image"]}
            for expected_code in (50714, 50721, 50722, 50778, 50779, 50964, 50965, 51008, 51022):
                self.assertIn(expected_code, codes)

    def test_tilt_immune_radial_flat_field_rejects_screen_gradient(self):
        """Verify radial flat-field strips diagonal LCD/wall illumination tilt while recovering optical vignetting."""
        import gpr_calibrate_sensor
        h, w = 96, 128
        yy, xx = np.mgrid[0:h, 0:w]
        u = 2.0 * (xx / (w - 1)) - 1.0
        v = 2.0 * (yy / (h - 1)) - 1.0
        r2 = 0.5 * (u * u + v * v)
        optical_vig = 1.0 - 0.24 * r2
        lcd_diagonal_tilt = np.exp(0.28 * u + 0.22 * v)  # strong asymmetric screen viewing-angle ramp!
        frame = np.clip(np.round(256.0 + 1800.0 * optical_vig * lcd_diagonal_tilt), 0, 4095).astype(np.uint16)

        grids, diag = gpr_calibrate_sensor.compute_flat_field_gain_maps(
            [frame, frame], 256.0, grid_rows=12, grid_cols=16, mode="radial", return_diagnostics=True,
        )
        self.assertGreater(diag["illumination_tilt_pct"], 80.0)
        g0 = np.array(grids[0], dtype=np.float64)
        # All 4 corners must be symmetric and >= 1.25 (never < 1.0 in the bright bottom-right corner!)
        self.assertAlmostEqual(g0[0, 0], g0[-1, -1], places=4)
        self.assertAlmostEqual(g0[0, -1], g0[-1, 0], places=4)
        self.assertGreaterEqual(float(g0.min()), 1.0)
        self.assertAlmostEqual(float(g0[0, 0]), 1.0 / 0.76, delta=0.05)

    def test_temporal_bayer_wiener_denoiser_and_motion_preservation(self):
        """Verify 5-frame DNG NoiseProfile (51041) Bayer temporal Wiener filter improves SNR > 4 dB with zero ghosting."""
        import raw_media
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 128, 96, 12
            span = 4095.0 - 256.0
            alpha_adu, read_adu = 1.5152, 4.98  # Sony IMX477 ISO 1600
            dng_s = alpha_adu / span
            dng_o = (read_adu / span) ** 2

            cal = metadata(width=w, height=h, bits=bits, cfa="BGGR")
            np_bytes = struct.pack("<8d", *(dng_s, dng_o) * 4)
            cal["image"].append(raw_media.record(51041, 12, 8, np_bytes))
            raw_media.validate(cal)
            meta_p = root / "iso1600_meta.json"
            meta_p.write_text(json.dumps(cal))

            yy, xx = np.mgrid[0:h, 0:w]
            clean_bg = np.where((xx // 16) % 2 == 0, 900.0, 1500.0)
            rng = np.random.default_rng(20261211)
            raw_paths = []
            gt_mid = None
            for fi in range(5):
                sig = clean_bg.copy()
                # Fast moving vertical bar shifts +20 px per frame (at x=54..66 in middle frame fi=2)
                bx0 = 14 + fi * 20
                sig[24:72, bx0:bx0 + 12] = 3100.0
                if fi == 2:
                    gt_mid = sig.copy()
                var_adu = alpha_adu * sig + read_adu * read_adu
                noisy = np.clip(np.round(256.0 + sig + rng.normal(0.0, np.sqrt(var_adu))), 0, 4095).astype(np.uint16)
                rp = root / f"f_{fi}.raw"
                noisy.tofile(rp)
                raw_paths.append(rp)

            gt_raw_p = root / "gt_mid.raw"
            np.clip(np.round(256.0 + gt_mid), 0, 4095).astype(np.uint16).tofile(gt_raw_p)
            gt_clip = root / "gt.gvid"
            subprocess.run([
                str(args.capture), "--input", str(gt_raw_p), "--source-metadata", str(meta_p),
                "--output", str(gt_clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "1", "--fps-num", "24", "--fps-den", "1", "--workspace-mib", "0",
            ], check=True, capture_output=True)

            noisy_clip = root / "noisy5.gvid"
            subprocess.run([
                str(args.capture),
                *sum([["--input", str(p)] for p in raw_paths], []),
                *sum([["--source-metadata", str(meta_p)] for _ in raw_paths], []),
                "--output", str(noisy_clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "5", "--queue", "8", "--submit-timeout-ms", "1000",
                "--fps-num", "24", "--fps-den", "1", "--workspace-mib", "0",
            ], check=True, capture_output=True)

            spec_p = root / "spec.txt"
            spec_lines = ["LOOK 0.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 1.0 1.0 1.0 0.0 0.0 0"]
            for _ in range(5):
                spec_lines.append(f"FRAME 256.0 4095.0 1.0 1.0 1.0 1 0 0 0 1 0 0 0 1 {dng_s:.8e} {dng_o:.8e}")
            spec_p.write_text("\n".join(spec_lines) + "\n")

            gt_rgb_p = root / "gt.rgb48"
            off_rgb_p = root / "off.rgb48"
            den_rgb_p = root / "den5.rgb48"
            subprocess.run([str(args.render_pipe), "--clip", str(gt_clip), "--spec", str(spec_p),
                            "--dpc", "off", "--output-raw", str(gt_rgb_p)], check=True, capture_output=True)
            subprocess.run([str(args.render_pipe), "--clip", str(noisy_clip), "--spec", str(spec_p),
                            "--dpc", "off", "--temporal-denoise", "off", "--output-raw", str(off_rgb_p)], check=True, capture_output=True)
            subprocess.run([str(args.render_pipe), "--clip", str(noisy_clip), "--spec", str(spec_p),
                            "--dpc", "off", "--temporal-denoise", "5f", "--output-raw", str(den_rgb_p)], check=True, capture_output=True)

            gt_img = np.fromfile(gt_rgb_p, dtype="<u2").reshape(h, w, 3).astype(np.float64) / 65535.0
            off_mid = np.fromfile(off_rgb_p, dtype="<u2").reshape(5, h, w, 3)[2].astype(np.float64) / 65535.0
            den_mid = np.fromfile(den_rgb_p, dtype="<u2").reshape(5, h, w, 3)[2].astype(np.float64) / 65535.0

            # 1. Static region (top strip y=4..20): MSE must drop by > 3.2x (> +5 dB PSNR improvement!)
            mse_off = float(np.mean((off_mid[4:20, 8:-8] - gt_img[4:20, 8:-8]) ** 2))
            mse_den = float(np.mean((den_mid[4:20, 8:-8] - gt_img[4:20, 8:-8]) ** 2))
            self.assertLess(mse_den, mse_off / 3.2)

            # 2. Moving bar in frame #2 (y=30..66, x=56..64) & frame #1's vacated spot (x=36..44): zero ghosting!
            bar_err = float(np.abs(den_mid[30:66, 56:64].mean() - gt_img[30:66, 56:64].mean()))
            vacated_err = float(np.abs(den_mid[30:66, 36:44].mean() - gt_img[30:66, 36:44].mean()))
            self.assertLess(bar_err, 0.025)
            self.assertLess(vacated_err, 0.025)

    def test_opcode_list3_lateral_ca_correction_and_wav_sidecar_auto_mux(self):
        """Verify OpcodeList3 WarpRectilinear lateral-CA removal in C++ and <stem>.wav 24-bit PCM auto-mux."""
        import gpr_calibrate_sensor
        import raw_media
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 160, 120, 12
            yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
            cx, cy = (w - 1) * 0.5, (h - 1) * 0.5

            # Scene: optical bandlimited bright border ring near corners; Red channel magnified outward by 1.045x (~3.5 px CA!)
            def box_ring(x_grid, y_grid):
                r_ell = np.hypot((x_grid - cx) / 56.0, (y_grid - cy) / 38.0)
                band = 0.5 * (1.0 + np.tanh((r_ell - 0.72) * 14.0)) * 0.5 * (1.0 - np.tanh((r_ell - 1.04) * 14.0))
                return 300.0 + 2300.0 * band

            g_true = box_ring(xx, yy)
            # Red feature expanded outward by 1.045x on the sensor => observed at r_sensor = 1.045 * r_true
            r_sensor = box_ring(cx + (xx - cx) / 1.045, cy + (yy - cy) / 1.045)
            b_sensor = g_true

            bayer = np.zeros((h, w), dtype=np.uint16)
            bayer[0::2, 0::2] = np.round(256.0 + b_sensor[0::2, 0::2]).astype(np.uint16)
            bayer[0::2, 1::2] = np.round(256.0 + g_true[0::2, 1::2]).astype(np.uint16)
            bayer[1::2, 0::2] = np.round(256.0 + g_true[1::2, 0::2]).astype(np.uint16)
            bayer[1::2, 1::2] = np.round(256.0 + r_sensor[1::2, 1::2]).astype(np.uint16)
            raw_p = root / "ca.raw"
            bayer.tofile(raw_p)

            cal = metadata(width=w, height=h, bits=bits, cfa="BGGR")
            warp_bytes = gpr_calibrate_sensor.pack_dng_warp_rectilinear(
                [(1.045, 0.0, 0.0, 0.0), (1.0, 0.0, 0.0, 0.0), (1.0, 0.0, 0.0, 0.0)], 0.5, 0.5,
            )
            cal["image"].append(raw_media.record(51022, 7, len(warp_bytes), warp_bytes))
            raw_media.validate(cal)
            meta_p = root / "ca_meta.json"
            meta_p.write_text(json.dumps(cal))

            clip_p = root / "take_ca.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(raw_p), "--source-metadata", str(meta_p),
                "--output", str(clip_p), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "2", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True)

            spec_p = root / "ca_spec.txt"
            spec_p.write_text(
                "LOOK 0.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 1.0 1.0 1.0 0.0 0.0 0\n"
                "WARP 0 0.5 0.5 1.045 0 0 0 0 0\n"
                "WARP 1 0.5 0.5 1.000 0 0 0 0 0\n"
                "WARP 2 0.5 0.5 1.000 0 0 0 0 0\n"
                "FRAME 256.0 4095.0 1.0 1.0 1.0 1 0 0 0 1 0 0 0 1\n"
                "FRAME 256.0 4095.0 1.0 1.0 1.0 1 0 0 0 1 0 0 0 1\n"
            )
            raw_noca = root / "noca.rgb48"
            raw_ca = root / "ca.rgb48"
            subprocess.run([str(args.render_pipe), "--clip", str(clip_p), "--spec", str(spec_p),
                            "--ca-correct", "off", "--output-raw", str(raw_noca)], check=True, capture_output=True)
            subprocess.run([str(args.render_pipe), "--clip", str(clip_p), "--spec", str(spec_p),
                            "--ca-correct", "on", "--output-raw", str(raw_ca)], check=True, capture_output=True)

            im_noca = np.fromfile(raw_noca, dtype="<u2").reshape(2, h, w, 3)[0].astype(np.float64) / 65535.0
            im_ca = np.fromfile(raw_ca, dtype="<u2").reshape(2, h, w, 3)[0].astype(np.float64) / 65535.0
            fringe_noca = float(np.mean(np.abs(im_noca[:, :, 0] - im_noca[:, :, 1])))
            fringe_ca = float(np.mean(np.abs(im_ca[:, :, 0] - im_ca[:, :, 1])))
            self.assertLess(fringe_ca, fringe_noca * 0.40)

            # Write a 24-bit PCM <stem>.wav sidecar (take_ca.wav) and verify auto-mux in gpr_cam.py render!
            if shutil.which("ffmpeg"):
                wav_p = root / "take_ca.wav"
                n_samp = 4000
                pcm24 = b"\x00\x10\x02" * (n_samp * 2)
                fmt = struct.pack("<HHIIHH", 1, 2, 48000, 48000 * 6, 6, 24)
                body = b"WAVEfmt " + struct.pack("<I", 16) + fmt + b"data" + struct.pack("<I", len(pcm24)) + pcm24
                wav_p.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)

                mov_p = root / "take_ca.mov"
                ren_out = subprocess.run([
                    sys.executable, str(TOOLS / "gpr_cam.py"), "render", str(clip_p),
                    "--output", str(mov_p), "--temporal-denoise", "3f",
                    "--render-pipe-bin", str(args.render_pipe),
                ], check=True, capture_output=True, text=True)
                rep = json.loads(ren_out.stdout)
                self.assertTrue(rep["lateral_ca_correction"])
                self.assertEqual(rep["temporal_denoise"], "3f")
                self.assertTrue(rep["audio_muxed"])
                self.assertEqual(rep["audio_codec"], "pcm_s24le")

            # Verify one-command Pi installer dry-run syntax check
            dry_res = subprocess.run(
                ["bash", str(TOOLS / "install_pi_hq.sh"), "--dry-run", "--build-deb", "--cinepi-redis", "127.0.0.1:6379"],
                check=True, capture_output=True, text=True,
            )
            self.assertIn("GPR_CPACK_DEB=ON", dry_res.stdout)

    def test_psf_starfield_calibration_and_deconvolution_render(self):
        """Verify 9-zone pinhole PSF/MTF50 calibration and C++ NoiseProfile-gated Richardson-Lucy deconvolution."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 192, 144, 12
            yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)

            # Synthesize a 6x5 pinhole starfield with tight center PSF (sigma=1.2 px) and wider corner PSF (sigma=2.4 px)
            star_img = np.zeros((h, w), dtype=np.float64)
            cx_i, cy_i = (w - 1) * 0.5, (h - 1) * 0.5
            for gy in np.linspace(22, h - 22, 5):
                for gx in np.linspace(24, w - 24, 6):
                    r_norm = math.hypot((gx - cx_i) / cx_i, (gy - cy_i) / cy_i) / math.sqrt(2.0)
                    sig = 1.2 + 1.4 * r_norm
                    star_img += 2600.0 * np.exp(-((xx - gx) ** 2 + (yy - gy) ** 2) / (2.0 * sig * sig))

            star_bayer = np.clip(np.round(256.0 + star_img), 0, 4095).astype(np.uint16)
            star_raw = root / "stars.raw"
            star_bayer.tofile(star_raw)
            meta_p = root / "meta.json"
            meta_p.write_text(json.dumps(metadata(width=w, height=h, bits=bits, cfa="BGGR")))

            star_clip = root / "stars.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(star_raw), "--source-metadata", str(meta_p),
                "--output", str(star_clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "2", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True)

            psf_json = root / "psf.json"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "calibrate", "psf",
                str(star_clip), "--aperture", "1.4", "--decoder-bin", str(args.decoder),
                "--output", str(psf_json),
            ], check=True, capture_output=True)
            psf = json.loads(psf_json.read_text())
            self.assertEqual(psf["schema"], "gpr.psf_profile.v1")
            self.assertGreaterEqual(psf["dots_detected"], 20)
            # Corner PSF must be wider (higher FWHM, lower MTF50) than center PSF!
            self.assertGreater(psf["corner_fwhm_px"], psf["center_fwhm_px"] * 1.15)
            self.assertLess(psf["corner_mtf50_cy_px"], psf["center_mtf50_cy_px"])

            # Now test C++ Richardson-Lucy deconvolution on a Gaussian-blurred high-contrast bar chart
            sharp_bar = np.where((xx >= 50) & (xx <= 140) & (yy >= 40) & (yy <= 104), 2400.0, 400.0)
            # Apply 7x7 Gaussian blur (sigma = 1.6 px)
            ky, kx = np.mgrid[-3:4, -3:4].astype(np.float64)
            k7 = np.exp(-(kx * kx + ky * ky) / (2.0 * 1.6 * 1.6))
            k7 /= k7.sum()
            pad = np.pad(sharp_bar, 3, mode="edge")
            blurred = np.zeros_like(sharp_bar)
            for dy in range(7):
                for dx in range(7):
                    blurred += k7[dy, dx] * pad[dy:dy + h, dx:dx + w]
            blur_raw = root / "blur.raw"
            np.clip(np.round(256.0 + blurred), 0, 4095).astype(np.uint16).tofile(blur_raw)
            blur_clip = root / "blur.gvid"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                "--input", str(blur_raw), "--source-metadata", str(meta_p),
                "--output", str(blur_clip), "--width", str(w), "--height", str(h),
                "--cfa", "BGGR", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "1", "--fps", "24",
                "--workspace-mib", "0", "--capture-bin", str(args.capture),
            ], check=True, capture_output=True)

            spec_lines = ["LOOK 0.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 1.0 1.0 1.0 0.0 0.0 0"]
            k7_flat = " ".join(f"{v:.7f}" for v in k7.reshape(-1))
            for zr in range(3):
                for zc in range(3):
                    spec_lines.append(f"PSF {zr} {zc} 7 {k7_flat}")
            spec_lines.append("FRAME 256.0 4095.0 1.0 1.0 1.0 1 0 0 0 1 0 0 0 1 1.0e-5 1.0e-8")
            sp = root / "psf_spec.txt"
            sp.write_text("\n".join(spec_lines) + "\n")

            out_off = root / "psf_off.rgb48"
            out_on = root / "psf_on.rgb48"
            subprocess.run([str(args.render_pipe), "--clip", str(blur_clip), "--spec", str(sp),
                            "--psf-deconvolve", "off", "--output-raw", str(out_off)], check=True, capture_output=True)
            subprocess.run([str(args.render_pipe), "--clip", str(blur_clip), "--spec", str(sp),
                            "--psf-deconvolve", "on", "--psf-iters", "4", "--output-raw", str(out_on)], check=True, capture_output=True)

            im_off = np.fromfile(out_off, dtype="<u2").reshape(h, w, 3).astype(np.float64) / 65535.0
            im_on = np.fromfile(out_on, dtype="<u2").reshape(h, w, 3).astype(np.float64) / 65535.0
            # Peak edge gradient at the vertical bar edge (x=47..54, y=50..94) must be > 22% steeper after damped RL!
            grad_off = float(np.max(np.abs(np.diff(im_off[50:94, 46:56, 1], axis=1))))
            grad_on = float(np.max(np.abs(np.diff(im_on[50:94, 46:56, 1], axis=1))))
            self.assertGreater(grad_on, grad_off * 1.22)
            # Verify damping prevents ringing blow-up on the dark background
            self.assertLess(float(np.mean(im_on[50:94, 10:30, 1])), float(np.mean(im_off[50:94, 10:30, 1])) + 0.01)

    def test_filmic_logc_highlight_recovery_and_calibrated_an02_cli(self):
        """Verify highlight reconstruction eliminates magenta clipping, LogC3 maps 18% grey to ~0.391,
        and gpr_capture_app/gpr_cam.py accept calibrated AN02 noise flags."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            w, h, bits = 64, 64, 12
            # Left half: 18% linear mid-grey; Right half: daylight-WB clipped highlight (G=4095, R=2400, B=2600)
            raw = np.zeros((h, w), dtype="<u2")
            raw[:, :32] = int(round(256 + 0.18 * (4095 - 256)))
            # BGGR: (0,0)=B, (0,1)=G, (1,0)=G, (1,1)=R
            raw[0::2, 32::2] = 2800  # B (~0.66)
            raw[0::2, 33::2] = 4095  # G (1.00 clipped!)
            raw[1::2, 32::2] = 4095  # G (1.00 clipped!)
            raw[1::2, 33::2] = 2600  # R (~0.61)
            raw_p = root / "hl.raw"
            raw.tofile(raw_p)

            # Verify calibrated AN02 CLI flags work and step=1.0 is smaller than step=0.5
            clip_05 = root / "hl_05.gvid"
            clip_10 = root / "hl_10.gvid"
            for clip, step in ((clip_05, "0.50"), (clip_10, "1.00")):
                subprocess.run([
                    sys.executable, str(TOOLS / "gpr_cam.py"), "record",
                    "--input", str(raw_p), "--output", str(clip),
                    "--width", str(w), "--height", str(h),
                    "--cfa", "BGGR", "--sample-bits", str(bits),
                    "--codec", "an02", "--frames", "1", "--fps", "24",
                    "--black-level", "256", "--white-level", "4095",
                    "--noise-alpha", "0.08", "--noise-read-sigma", "2.26", "--step-sigma", step,
                    "--workspace-mib", "0", "--capture-bin", str(args.capture),
                ], check=True, capture_output=True)
            self.assertLessEqual(clip_10.stat().st_size, clip_05.stat().st_size)

            # Render with daylight WB [2.4, 1.0, 1.8]: strict rec709 vs filmic vs logc
            sp = root / "hl_spec.txt"
            sp.write_text(
                "LOOK 0.0 1.0 1.0 1.0 0.0 0.0 0.0 1.0 1.0 1.0 1.0 0.0 0.0 0\n"
                "FRAME 256.0 4095.0 2.4 1.0 1.8 1 0 0 0 1 0 0 0 1 1.0e-5 1.0e-8\n"
            )
            out_filmic = root / "filmic.rgb48"
            out_logc = root / "logc.rgb48"
            subprocess.run([str(args.render_pipe), "--clip", str(clip_05), "--spec", str(sp),
                            "--transfer", "filmic", "--output-raw", str(out_filmic)], check=True, capture_output=True)
            subprocess.run([str(args.render_pipe), "--clip", str(clip_05), "--spec", str(sp),
                            "--transfer", "logc", "--output-raw", str(out_logc)], check=True, capture_output=True)

            im_f = np.fromfile(out_filmic, dtype="<u2").reshape(h, w, 3).astype(np.float64) / 65535.0
            im_l = np.fromfile(out_logc, dtype="<u2").reshape(h, w, 3).astype(np.float64) / 65535.0
            # Highlight recovery + filmic desat must neutralize the clipped highlight (R ~= G ~= B, no magenta cast!)
            hl_rgb = im_f[20:44, 42:56].mean(axis=(0, 1))
            self.assertLess(abs(hl_rgb[0] - hl_rgb[1]), 0.02)
            self.assertLess(abs(hl_rgb[2] - hl_rgb[1]), 0.02)
            # LogC3 must map 18% linear mid-grey (G channel, WB=1.0) to ARRI LogC3 ~0.391
            mid_g = float(im_l[20:44, 8:24, 1].mean())
            self.assertAlmostEqual(mid_g, 0.391, delta=0.015)

    def test_cinemadng_folder_ingest_roundtrip(self):
        """Verify gpr_cam.py ingest packs a CinemaDNG folder into a single calibrated .gvid that inspects & renders cleanly."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dng_dir = root / "CINEPI_TEST_CLIP"
            dng_dir.mkdir()
            w, h, bits = 64, 64, 12
            rng = np.random.default_rng(7)
            for i in range(4):
                arr = np.clip(256 + 1200 + rng.normal(0, 3.0, (h, w)), 0, 4095).astype("<u2")
                tifffile.imwrite(
                    dng_dir / f"frame_{i:04d}.dng",
                    arr,
                    photometric="cfa",
                    extratags=[
                        (33421, "H", 2, (2, 2), False),
                        (33422, "B", 4, (2, 1, 1, 0), False),  # BGGR
                        (50706, "B", 4, (1, 4, 0, 0), False),
                        (50714, "I", 1, (256,), False),
                        (50717, "I", 1, (4095,), False),
                    ],
                )
            out_gvid = root / "ingested.gvid"
            res = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "ingest",
                str(dng_dir), "--output", str(out_gvid),
                "--codec", "an02", "--step-sigma", "0.75", "--fps", "24",
                "--capture-bin", str(args.capture),
            ], check=True, capture_output=True, text=True)
            info = json.loads(res.stdout)
            self.assertEqual(info["frames"], 4)
            self.assertEqual(info["codec"], "AN02")
            self.assertGreater(info["compression_ratio_vs_dng"], 1.5)
            # Verify clip inspects cleanly with 4 verified frames
            insp = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "inspect", str(out_gvid),
            ], check=True, capture_output=True, text=True)
            idata = json.loads(insp.stdout)
            self.assertEqual(idata["frame_count"], 4)
            self.assertTrue(idata["complete"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--capture", required=True, type=Path)
    parser.add_argument("--decoder", required=True, type=Path)
    parser.add_argument("--render-pipe", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    unittest.main(argv=[sys.argv[0], *remaining])
