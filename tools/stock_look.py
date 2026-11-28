#!/usr/bin/env python3
"""Portable camera-to-post look recipes (gpr.look.v1) with ACES AMF XML & OCIO v2 interop.

A look recipe travels alongside (or embedded in) GVID/GPR metadata without mutating
the underlying Bayer sensor negative. Older readers ignore it and decode the raw
sensor data; newer readers reproduce the exact approved look deterministically.
"""
import argparse
import hashlib
import json
import math
from pathlib import Path
import xml.etree.ElementTree as ET

import numpy as np

SCHEMA = "gpr.look.v1"
AMF_NS = "urn:ampas:aces:amf:v2.0"
CDL_NS = "urn:ASC:CDL:v1.01"


def default_look(name="neutral-reference", exposure_ev=0.0):
    return {
        "schema": SCHEMA,
        "name": name,
        "working_space": "ACES2065-1",
        "ocio_config": "ocio://studio-config-v2.1.0_aces-v1.3_ocio-v2.3",
        "input_transform_id": "urn:ampas:aces:transformId:v2.0:IDT.Generic.DNG.Linear.a2.v1",
        "output_transform_id": "urn:ampas:aces:transformId:v2.0:Output.Academy.Rec709_100nit_in_Rec709_BT1886.a2.v1",
        "exposure_ev": float(exposure_ev),
        "cdl": {
            "slope": [1.0, 1.0, 1.0],
            "offset": [0.0, 0.0, 0.0],
            "power": [1.0, 1.0, 1.0],
            "saturation": 1.0,
        },
        "highlight_knee": 0.0,
        "grain": {
            "enabled": False,
            "sigma": 0.0,
            "seed_base": 0,
            "domain": "display_rec709",
        },
        "optional_ml": None,
    }


def validate(look: dict) -> dict:
    if not isinstance(look, dict) or look.get("schema") != SCHEMA:
        raise ValueError(f"look schema must be {SCHEMA}")
    if not isinstance(look.get("name"), str) or not look["name"].strip():
        raise ValueError("look name must be a non-empty string")
    ev = float(look.get("exposure_ev", 0.0))
    if not math.isfinite(ev) or abs(ev) > 12.0:
        raise ValueError("exposure_ev out of range [-12, 12]")
    cdl = look.get("cdl")
    if not isinstance(cdl, dict):
        raise ValueError("cdl block is required")
    for k in ("slope", "offset", "power"):
        v = cdl.get(k)
        if not isinstance(v, list) or len(v) != 3 or not all(isinstance(x, (int, float)) and math.isfinite(x) for x in v):
            raise ValueError(f"cdl.{k} must be 3 finite numbers")
    if any(x <= 0 for x in cdl["slope"]) or any(x <= 0 for x in cdl["power"]):
        raise ValueError("cdl.slope and cdl.power must be strictly positive")
    sat = float(cdl.get("saturation", 1.0))
    if not math.isfinite(sat) or sat < 0.0 or sat > 4.0:
        raise ValueError("cdl.saturation out of range [0, 4]")
    knee = float(look.get("highlight_knee", 0.0))
    if not math.isfinite(knee) or knee < 0.0 or knee >= 1.0:
        raise ValueError("highlight_knee must be in [0, 1)")
    grain = look.get("grain", {})
    if grain.get("enabled"):
        sigma = float(grain.get("sigma", 0.0))
        if not math.isfinite(sigma) or sigma < 0.0 or sigma > 0.25:
            raise ValueError("grain.sigma out of range [0, 0.25]")
        if not isinstance(grain.get("seed_base"), int):
            raise ValueError("grain.seed_base must be an integer")
    ml = look.get("optional_ml")
    if ml is not None:
        if not isinstance(ml, dict) or not ml.get("model_id") or not ml.get("model_sha256"):
            raise ValueError("optional_ml must declare model_id and model_sha256")
    return look


def recipe_sha256(look: dict) -> str:
    validate(look)
    canonical = json.dumps(look, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(canonical).hexdigest()


def to_amf_xml(look: dict) -> str:
    """Serialize a gpr.look.v1 recipe into an ACES Metadata File (AMF) XML document."""
    validate(look)
    ET.register_namespace("aces", AMF_NS)
    ET.register_namespace("cdl", CDL_NS)
    root = ET.Element(f"{{{AMF_NS}}}acesMetadataFile", {"version": "2.0"})
    info = ET.SubElement(root, f"{{{AMF_NS}}}amfInfo")
    ET.SubElement(info, f"{{{AMF_NS}}}description").text = look["name"]
    ET.SubElement(info, f"{{{AMF_NS}}}uuid").text = f"urn:uuid:gpr-look-{recipe_sha256(look)[:32]}"

    pipe = ET.SubElement(root, f"{{{AMF_NS}}}pipeline")
    idt = ET.SubElement(pipe, f"{{{AMF_NS}}}inputTransform", {"applied": "false"})
    ET.SubElement(idt, f"{{{AMF_NS}}}transformId").text = look.get("input_transform_id", "")

    lmt = ET.SubElement(pipe, f"{{{AMF_NS}}}lookTransform", {"applied": "false"})
    ET.SubElement(lmt, f"{{{AMF_NS}}}description").text = look["name"]
    cdl = look["cdl"]
    sop = ET.SubElement(lmt, f"{{{CDL_NS}}}SOPNode")
    ET.SubElement(sop, f"{{{CDL_NS}}}Slope").text = " ".join(f"{x:.8g}" for x in cdl["slope"])
    ET.SubElement(sop, f"{{{CDL_NS}}}Offset").text = " ".join(f"{x:.8g}" for x in cdl["offset"])
    ET.SubElement(sop, f"{{{CDL_NS}}}Power").text = " ".join(f"{x:.8g}" for x in cdl["power"])
    sat = ET.SubElement(lmt, f"{{{CDL_NS}}}SatNode")
    ET.SubElement(sat, f"{{{CDL_NS}}}Saturation").text = f"{cdl['saturation']:.8g}"

    odt = ET.SubElement(pipe, f"{{{AMF_NS}}}outputTransform")
    ET.SubElement(odt, f"{{{AMF_NS}}}transformId").text = look.get("output_transform_id", "")

    # Carry non-CDL deterministic parameters (exposure, knee, grain, OCIO, optional ML) in an extension node.
    ext = ET.SubElement(root, f"{{{AMF_NS}}}gprLookExtension")
    ext.text = json.dumps(look, sort_keys=True, separators=(",", ":"))
    return ET.tostring(root, encoding="unicode", xml_declaration=True)


def from_amf_xml(xml_text: str) -> dict:
    """Parse an AMF XML document back into a validated gpr.look.v1 recipe."""
    root = ET.fromstring(xml_text)
    ext = root.find(f"{{{AMF_NS}}}gprLookExtension")
    if ext is not None and ext.text:
        return validate(json.loads(ext.text))
    # Fallback: reconstruct from standard AMF/CDL nodes only.
    look = default_look()
    desc = root.find(f".//{{{AMF_NS}}}amfInfo/{{{AMF_NS}}}description")
    if desc is not None and desc.text:
        look["name"] = desc.text
    idt = root.find(f".//{{{AMF_NS}}}inputTransform/{{{AMF_NS}}}transformId")
    if idt is not None and idt.text:
        look["input_transform_id"] = idt.text
    odt = root.find(f".//{{{AMF_NS}}}outputTransform/{{{AMF_NS}}}transformId")
    if odt is not None and odt.text:
        look["output_transform_id"] = odt.text
    for tag, key in (("Slope", "slope"), ("Offset", "offset"), ("Power", "power")):
        node = root.find(f".//{{{CDL_NS}}}{tag}")
        if node is not None and node.text:
            look["cdl"][key] = [float(x) for x in node.text.split()]
    sat = root.find(f".//{{{CDL_NS}}}Saturation")
    if sat is not None and sat.text:
        look["cdl"]["saturation"] = float(sat.text)
    return validate(look)


def apply_look_linear(rgb_linear: np.ndarray, look: dict, frame_index: int = 0) -> np.ndarray:
    """Apply a validated gpr.look.v1 recipe deterministically to float32 linear RGB [0..inf) -> uint16 Rec.709."""
    validate(look)
    x = np.asarray(rgb_linear, dtype=np.float32)
    if x.ndim != 3 or x.shape[2] != 3:
        raise ValueError("rgb_linear must have shape (H, W, 3)")
    # 1. Exposure lift in scene-linear space
    x = x * float(2.0 ** look["exposure_ev"])
    # 2. ASC CDL (Slope -> Offset -> Power -> Saturation)
    cdl = look["cdl"]
    slope = np.array(cdl["slope"], dtype=np.float32)
    offset = np.array(cdl["offset"], dtype=np.float32)
    power = np.array(cdl["power"], dtype=np.float32)
    x = np.power(np.maximum(x * slope + offset, 0.0), power)
    sat = float(cdl["saturation"])
    if sat != 1.0:
        luma = (0.2126 * x[..., 0] + 0.7152 * x[..., 1] + 0.0722 * x[..., 2])[..., None]
        x = np.maximum(luma + sat * (x - luma), 0.0)
    # 3. Optional soft highlight knee
    knee = float(look.get("highlight_knee", 0.0))
    if knee > 0.0:
        over = np.maximum(x - knee, 0.0)
        x = np.where(x > knee, knee + (1.0 - knee) * over / (over + (1.0 - knee)), x)
    x = np.clip(x, 0.0, 1.0)
    # 4. Rec.709 OETF
    out = np.where(x < 0.018, 4.5 * x, 1.099 * (np.maximum(x, 0.018) ** 0.45) - 0.099)
    # 5. Optional deterministic midtone-weighted grain
    grain = look.get("grain", {})
    if grain.get("enabled") and float(grain.get("sigma", 0.0)) > 0.0:
        rng = np.random.default_rng(int(grain["seed_base"]) + int(frame_index))
        noise = rng.normal(0.0, float(grain["sigma"]), size=(out.shape[0], out.shape[1], 1)).astype(np.float32)
        mid_w = (4.0 * out * (1.0 - out)).mean(axis=-1, keepdims=True)
        out = np.clip(out + noise * mid_w, 0.0, 1.0)
    return np.round(np.clip(out, 0.0, 1.0) * 65535.0).astype(np.uint16)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="cmd", required=True)
    e = sub.add_parser("export-amf", help="Convert gpr.look.v1 JSON to ACES AMF XML")
    e.add_argument("input", type=Path)
    e.add_argument("output", type=Path)
    i = sub.add_parser("import-amf", help="Convert ACES AMF XML to gpr.look.v1 JSON")
    i.add_argument("input", type=Path)
    i.add_argument("output", type=Path)
    a = p.parse_args()
    if a.cmd == "export-amf":
        look = validate(json.loads(a.input.read_text()))
        a.output.write_text(to_amf_xml(look))
    else:
        look = from_amf_xml(a.input.read_text())
        a.output.write_text(json.dumps(look, indent=2, sort_keys=True) + "\n")


if __name__ == "__main__":
    main()
