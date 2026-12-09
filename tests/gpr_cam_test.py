#!/usr/bin/env python3
"""End-to-end test for tools/gpr_cam.py: record (AN01 + look), inspect, recover (power-cut), export (DNG + AMF), render."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

import numpy as np
import tifffile

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
import stock_look
from raw_media_test import metadata


class GprCamTest(unittest.TestCase):
    def test_record_inspect_recover_export_and_render(self):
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

            # 2. Simulate mid-shot power cut (truncate last 60 bytes so END3 & last frame break)
            broken = root / "broken.gvid"
            data = clip.read_bytes()
            broken.write_bytes(data[:-60])
            recovered = root / "recovered.gvid"
            rec_out = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "recover", str(broken), str(recovered),
            ], check=True, capture_output=True, text=True)
            rec_info = json.loads(rec_out.stdout)
            self.assertGreaterEqual(rec_info["recovered_frames"], 3)
            self.assertFalse(rec_info["source_was_complete"])

            # Verify recovered clip now passes strict inspect with END3!
            insp2 = subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "inspect", str(recovered),
            ], check=True, capture_output=True, text=True)
            info2 = json.loads(insp2.stdout)
            self.assertTrue(info2["end_marker_verified"])
            self.assertEqual(info2["frame_count"], rec_info["recovered_frames"])

            # 3. Export calibrated editable DNGs from recovered AN01 clip
            dng_dir = root / "dngs"
            subprocess.run([
                sys.executable, str(TOOLS / "gpr_cam.py"), "export", str(recovered),
                "--out-dir", str(dng_dir), "--decoder-bin", str(args.decoder),
            ], check=True, capture_output=True, text=True)
            dng0 = tifffile.imread(dng_dir / "000000.dng")
            self.assertEqual(dng0.shape, (h, w))

            # 4. Render ProRes 422 HQ if ffmpeg is present
            if shutil.which("ffmpeg"):
                mov = root / "shot.mov"
                ren_out = subprocess.run([
                    sys.executable, str(TOOLS / "gpr_cam.py"), "render", str(recovered),
                    "--output", str(mov), "--decoder-bin", str(args.decoder),
                ], check=True, capture_output=True, text=True)
                ren_info = json.loads(ren_out.stdout)
                self.assertEqual(ren_info["look_name"], "cam-cli-test-look")
                self.assertTrue(mov.is_file() and mov.stat().st_size > 1000)

    def test_bggr_imx477_cfa_render(self):
        """Verify BGGR (Raspberry Pi 5 IMX477 CFA) record + DNG export + ProRes render."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 128, 96, 12
            # Uniform scene-neutral BGGR Bayer frame matching AsShotNeutral=(1/2, 1, 2/3)
            raw_arr = np.full((h, w), 1024, dtype=np.uint16)
            raw_arr[0::2, 0::2] = 700   # B
            raw_arr[1::2, 1::2] = 530   # R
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
                    "--output", str(mov), "--decoder-bin", str(args.decoder),
                ], check=True, capture_output=True, text=True)
                ren_info = json.loads(ren_out.stdout)
                self.assertEqual(ren_info["codec"], "bayer_lossless")
                self.assertEqual(ren_info["frames"], 2)
                self.assertTrue(mov.is_file() and mov.stat().st_size > 1000)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--capture", required=True, type=Path)
    parser.add_argument("--decoder", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    unittest.main(argv=[sys.argv[0], *remaining])
