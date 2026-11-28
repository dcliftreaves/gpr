#!/usr/bin/env python3
"""Compare reversible transforms on tightly packed little-endian Bayer words."""

import argparse
import ctypes as ct
import ctypes.util
import hashlib
import json
from pathlib import Path
import statistics
import time

import numpy as np


def load_zstd():
    name = ctypes.util.find_library("zstd")
    if not name:
        raise RuntimeError("Install the Zstandard shared library (libzstd)")
    library = ct.CDLL(name)
    buffer = ct.c_void_p
    size = ct.c_size_t
    signatures = {
        "ZSTD_compressBound": (size, [size]),
        "ZSTD_compress": (size, [buffer, size, buffer, size, ct.c_int]),
        "ZSTD_decompress": (size, [buffer, size, buffer, size]),
        "ZSTD_isError": (ct.c_uint, [size]),
        "ZSTD_getErrorName": (ct.c_char_p, [size]),
        "ZSTD_versionString": (ct.c_char_p, []),
    }
    for name, (restype, argtypes) in signatures.items():
        function = getattr(library, name)
        function.restype = restype
        function.argtypes = argtypes
    return library


def checked(library, result):
    if library.ZSTD_isError(result):
        raise RuntimeError(library.ZSTD_getErrorName(result).decode())
    return result


def measure(raw_path, width, height, repeats, level, library):
    raw = np.fromfile(raw_path, dtype="<u2")
    if raw_path.stat().st_size != width * height * 2 or raw.size != width * height:
        raise ValueError(f"{raw_path.name}: expected exactly {width * height * 2} bytes")
    rows = raw.reshape(height, width)
    shuffled = np.empty((2, raw.size), dtype=np.uint8)
    delta = np.empty_like(rows)
    decoded = np.empty_like(raw)
    compressed = ct.create_string_buffer(library.ZSTD_compressBound(raw.nbytes))
    source_hash = hashlib.sha256(raw).hexdigest()

    for mode in ("plain", "shuffle", "same-color-delta-shuffle"):
        timings = []
        for trial in range(repeats + 1):
            start = time.perf_counter()
            payload = raw
            if mode == "same-color-delta-shuffle":
                delta[:, :2] = rows[:, :2]
                # Keep the first sample of each Bayer column parity in every row.
                # Unsigned arithmetic wraps modulo 65536, including 16-bit input.
                np.subtract(rows[:, 2:], rows[:, :-2], out=delta[:, 2:])
                payload = delta
            if mode != "plain":
                shuffled[:] = payload.view(np.uint8).reshape(-1, 2).T
                payload = shuffled
            size = checked(library, library.ZSTD_compress(
                compressed, len(compressed), payload.ctypes.data, raw.nbytes, level
            ))
            if trial:
                timings.append((time.perf_counter() - start) * 1000)

        decoded_size = checked(library, library.ZSTD_decompress(
            decoded.ctypes.data, decoded.nbytes, compressed, size
        ))
        if decoded_size != raw.nbytes:
            raise RuntimeError("decoded size differs from input")
        if mode == "plain":
            restored = decoded
        else:
            restored = np.ascontiguousarray(decoded.view(np.uint8).reshape(2, -1).T)
            restored = restored.view("<u2").reshape(height, width)
            if mode == "same-color-delta-shuffle":
                for parity in range(2):
                    channel = restored[:, parity::2]
                    np.add.accumulate(channel, axis=1, dtype=np.uint16, out=channel)
        if not np.array_equal(restored.reshape(-1), raw):
            raise RuntimeError(f"{mode}: decoded pixels differ from input")
        print(json.dumps({
            "source": raw_path.name, "source_sha256": source_hash,
            "width": width, "height": height, "mode": mode,
            "zstd": library.ZSTD_versionString().decode(), "level": level,
            "encoded_bytes": size, "bits_per_sample": size * 8 / raw.size,
            "median_transform_and_encode_ms": statistics.median(timings),
            "exact_decode": True,
        }), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("raw", type=Path, nargs="+")
    parser.add_argument("--width", type=int, required=True)
    parser.add_argument("--height", type=int, required=True)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--level", type=int, default=1)
    args = parser.parse_args()
    if args.width < 2 or args.height < 1 or args.repeats < 1:
        parser.error("width must be at least 2; height and repeats must be positive")
    library = load_zstd()
    for path in args.raw:
        measure(path, args.width, args.height, args.repeats, args.level, library)


if __name__ == "__main__":
    main()
