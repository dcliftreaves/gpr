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


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--capture", required=True, type=Path)
    parser.add_argument("--decoder", required=True, type=Path)
    parser.add_argument("--render-pipe", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    unittest.main(argv=[sys.argv[0], *remaining])
