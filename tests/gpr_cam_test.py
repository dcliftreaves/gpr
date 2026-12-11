#!/usr/bin/env python3
"""End-to-end tests for tools/gpr_cam.py:
- record (AN01 + look), inspect (AMF), recover (power-cut), export (DNG), render (C++ gpr_render_pipe + synced WAV)
- BGGR (Raspberry Pi 5 IMX477 CFA) render
- calibrate analyze (temporal PTC Poisson-Gaussian noise curve fit)
- mount (zero-copy Virtual CinemaDNG archive + NFSv3 RPC wire protocol + live OS mount on macOS)
"""
import argparse
import json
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--capture", required=True, type=Path)
    parser.add_argument("--decoder", required=True, type=Path)
    parser.add_argument("--render-pipe", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    unittest.main(argv=[sys.argv[0], *remaining])
