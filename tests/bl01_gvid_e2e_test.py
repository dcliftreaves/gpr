#!/usr/bin/env python3
"""End-to-end GVID v3 BL01 bit-exact lossless capture, embedded ACES AMF look export, and editable DNG verification."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import numpy as np
import tifffile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import stock_look
import stock_video
from raw_media_test import metadata


class BL01GvidE2E(unittest.TestCase):
    def test_bl01_capture_bit_exact_dng_and_amf_look_export(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            w, h, bits = 128, 96, 12
            raw_paths, meta_paths, raw_arrays = [], [], []
            for idx in range(3):
                rng = np.random.default_rng(1000 + idx)
                arr = rng.integers(0, 1 << bits, size=(h, w), dtype=np.uint16)
                raw_arrays.append(arr)
                rp = root / f"in-{idx}.raw"
                arr.tofile(rp)
                mp = root / f"in-{idx}.json"
                mp.write_text(json.dumps(metadata(width=w, height=h, bits=bits)))
                raw_paths.append(rp)
                meta_paths.append(mp)

            look = stock_look.default_look("e2e-bl01-look", exposure_ev=0.25)
            look["cdl"] = {"slope": [1.05, 1.0, 0.95], "offset": [0.0, 0.0, 0.0], "power": [1.02, 1.0, 0.99], "saturation": 1.1}
            look["grain"] = {"enabled": True, "sigma": 0.005, "seed_base": 42, "domain": "display_rec709"}
            clip_meta = root / "clip_meta.json"
            clip_meta.write_text(json.dumps({"source_kind": "e2e_test", "look": look}))

            clip = root / "lossless.gvid"
            cmd = [
                str(args.capture),
                "--output", str(clip),
                "--width", str(w), "--height", str(h),
                "--cfa", "RGGB", "--sample-bits", str(bits),
                "--codec", "bl01", "--frames", "3",
                "--fps-num", "24", "--fps-den", "1",
                "--queue", "4", "--workspace-mib", "0",
                "--clip-metadata", str(clip_meta),
            ]
            for rp, mp in zip(raw_paths, meta_paths):
                cmd += ["--input", str(rp), "--source-metadata", str(mp)]
            subprocess.run(cmd, check=True, capture_output=True, text=True)

            # Inspect + export embedded look to ACES 2.0 AMF XML
            amf_path = root / "exported.amf"
            out_dir = root / "extracted"
            res = subprocess.run([
                sys.executable, str(Path(__file__).resolve().parents[1] / "tools/stock_video.py"),
                "extract", str(clip), "--decoder", str(args.decoder),
                "--out-dir", str(out_dir), "--editable", "dng",
                "--export-amf", str(amf_path),
            ], check=True, capture_output=True, text=True)
            receipt = json.loads(res.stdout)
            self.assertEqual(receipt["header"]["codec"], "bayer_lossless")
            self.assertTrue(receipt["end_marker_verified"])
            self.assertEqual(receipt["frame_count"], 3)
            self.assertTrue(amf_path.is_file())
            restored_look = stock_look.from_amf_xml(amf_path.read_text())
            self.assertEqual(stock_look.recipe_sha256(look), stock_look.recipe_sha256(restored_look))

            # Verify 100% bit-exact pixel equality across all 3 extracted DNGs!
            for idx, expected in enumerate(raw_arrays):
                dng = out_dir / f"{idx:06d}.dng"
                decoded = tifffile.imread(dng)
                self.assertTrue(np.array_equal(expected, decoded), f"frame {idx} was not bit-exact!")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--capture", required=True, type=Path)
    parser.add_argument("--decoder", required=True, type=Path)
    args, remaining = parser.parse_known_args()
    unittest.main(argv=[sys.argv[0], *remaining])
