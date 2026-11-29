#!/usr/bin/env python3
"""Tests for portable look recipes (gpr.look.v1), ACES AMF XML round-trips, and deterministic rendering."""
from pathlib import Path
import sys
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import stock_look


class StockLookTest(unittest.TestCase):
    def test_amf_roundtrip_and_determinism(self):
        look = stock_look.default_look("filmic-warm-v1", exposure_ev=0.5)
        look["cdl"] = {"slope": [1.04, 1.01, 0.96], "offset": [-0.01, 0.0, 0.01], "power": [1.05, 1.0, 0.98], "saturation": 1.08}
        look["highlight_knee"] = 0.72
        look["grain"] = {"enabled": True, "sigma": 0.0055, "seed_base": 20261128, "domain": "display_rec709"}

        xml = stock_look.to_amf_xml(look)
        self.assertIn("acesMetadataFile", xml)
        self.assertIn("SOPNode", xml)
        restored = stock_look.from_amf_xml(xml)
        self.assertEqual(stock_look.recipe_sha256(look), stock_look.recipe_sha256(restored))

        # Standard AMF without gprLookExtension still parses cleanly via CDL/IDT/ODT fallback
        stripped = xml.split("<aces:gprLookExtension>")[0] + "</aces:acesMetadataFile>"
        fallback = stock_look.from_amf_xml(stripped)
        self.assertEqual(fallback["name"], "filmic-warm-v1")
        self.assertAlmostEqual(fallback["cdl"]["saturation"], 1.08, places=5)
        self.assertEqual(len(fallback["cdl"]["slope"]), 3)

        # Deterministic pixel output across repeated runs, and distinct grain across frames
        img = np.linspace(0.0, 1.2, 64 * 64 * 3, dtype=np.float32).reshape(64, 64, 3)
        out0a = stock_look.apply_look_linear(img, look, frame_index=0)
        out0b = stock_look.apply_look_linear(img, restored, frame_index=0)
        out1 = stock_look.apply_look_linear(img, look, frame_index=1)
        self.assertTrue(np.array_equal(out0a, out0b))
        self.assertFalse(np.array_equal(out0a, out1))

    def test_invalid_look_rejected(self):
        bad = stock_look.default_look()
        bad["cdl"]["slope"] = [-1.0, 1.0, 1.0]
        with self.assertRaises(ValueError):
            stock_look.validate(bad)
        bad2 = stock_look.default_look()
        bad2["highlight_knee"] = 1.0
        with self.assertRaises(ValueError):
            stock_look.validate(bad2)


if __name__ == "__main__":
    unittest.main()
