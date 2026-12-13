#!/usr/bin/env python3
"""Zero-copy, zero-dependency Virtual CinemaDNG Mount for .gvid clips and whole-card reels.

Supports mounting either:
  1. A single .gvid clip (VC-5, AN01, AN02, or BL01) as a virtual CinemaDNG folder:
       - 000000.dng .. NNNNNN.dng  (calibrated CinemaDNG frames generated on-demand in RAM)
       - clip.amf                  (ACES 2.0 AMF look sidecar if embedded)
       - <stem>.wav / clip.wav     (synchronized WAV audio sidecar if present)
       - manifest.json             (clip metadata, CFR gap-padding stats & frame table)
  2. An entire directory / SD card / SSD of .gvid takes ("Whole-Reel Mode"), exposing every
     take simultaneously as its own DaVinci-Resolve-ready CinemaDNG subfolder (<take_stem>/)
     plus a top-level reel_manifest.json in < 0.2 seconds with zero disk extraction.

When --cfr-sync (pad_drops=True) is enabled, hardware monotonic pts_ns timestamps are
inspected to detect any dropped sensor frames and insert zero-cost virtual hold-frame DNGs
so Constant-Frame-Rate NLEs (DaVinci Resolve) never flash "Media Offline" or drift out of
audio sync.
"""
import argparse
from collections import OrderedDict
from email.utils import formatdate
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import platform
import re
import signal
import socketserver
import struct
import subprocess
import sys
import threading
import time
from urllib.parse import quote, unquote
from xml.sax.saxutils import escape as xml_escape
import zlib

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import raw_media
import stock_video
try:
    import stock_look
except ImportError:
    stock_look = None


def xdr_opaque(data: bytes) -> bytes:
    pad = (4 - (len(data) & 3)) & 3
    return struct.pack(">I", len(data)) + data + (b"\x00" * pad)


def xdr_str(s: str) -> bytes:
    return xdr_opaque(s.encode("utf-8"))


def xdr_read_opaque(buf: bytes, pos: int):
    (n,) = struct.unpack_from(">I", buf, pos)
    pos += 4
    data = buf[pos:pos + n]
    pos += n + ((4 - (n & 3)) & 3)
    return data, pos


class VirtualCinemaDngArchive:
    """Indexes a .gvid file without reading payloads and serves byte-accurate DNG slices on demand."""

    def __init__(self, clip_path: Path, render_pipe_bin: Path, decoder_bin: Path = None,
                 metadata_file: Path = None, recover: bool = False, cache_frames: int = 16,
                 pad_drops: bool = False):
        self.clip_path = clip_path.resolve()
        self.render_pipe_bin = render_pipe_bin
        self.decoder_bin = decoder_bin
        self.cache_frames = max(1, int(cache_frames))
        self.pad_drops = bool(pad_drops)
        self.mtime_ns = self.clip_path.stat().st_mtime_ns
        self.uid = os.getuid() if hasattr(os, "getuid") else 0
        self.gid = os.getgid() if hasattr(os, "getgid") else 0
        self.subdirs = []
        self.subdir_by_name = {}

        ext_meta = stock_video.decode_metadata(metadata_file.read_bytes()) if metadata_file else None

        raw_frames = []
        with self.clip_path.open("rb") as f:
            self.header = stock_video.read_header(f)
            w = self.header["width"]
            h = self.header["height"]
            self.raw_frame_bytes = w * h * 2

            if self.header["version"] == 2:
                idx = 0
                while True:
                    rec_hdr = f.read(32)
                    if not rec_hdr:
                        break
                    if len(rec_hdr) != 32:
                        if recover:
                            break
                        raise ValueError("truncated GVID v2 frame header")
                    magic, _ver, _rbytes, _fidx, pts_ns, psize, _flags = struct.unpack("<4sHHQQQI", rec_hdr)
                    if magic != b"FRM2":
                        raise ValueError("bad FRM2 magic")
                    poff = f.tell()
                    f.seek(psize, os.SEEK_CUR)
                    if ext_meta is None:
                        raise ValueError("GVID v2 clip requires --metadata-file for DNG tags")
                    raw_media.validate(ext_meta, self.header)
                    dng_hdr = raw_media.build_header(ext_meta, self.raw_frame_bytes, "dng")
                    raw_frames.append({
                        "raw_index": idx,
                        "pts_ns": pts_ns,
                        "payload_offset": poff,
                        "payload_size": psize,
                        "dng_header": dng_hdr,
                        "file_size": len(dng_hdr) + self.raw_frame_bytes,
                    })
                    idx += 1
            else:
                f.seek(64 + self.header["_metadata_size"])
                idx = 0
                default_dng_hdr = None
                if ext_meta is not None:
                    raw_media.validate(ext_meta, self.header)
                    default_dng_hdr = raw_media.build_header(ext_meta, self.raw_frame_bytes, "dng")
                file_len = self.clip_path.stat().st_size

                while True:
                    rec = f.read(48)
                    if not rec or len(rec) < 48:
                        if recover:
                            break
                        raise ValueError("truncated GVID v3 record")
                    tag = rec[:4]
                    if tag == b"END3":
                        break
                    if tag != b"FRM3":
                        if recover:
                            break
                        raise ValueError("unexpected GVID v3 record tag")
                    _, rbytes, _fidx, pts_ns, psize, msize, _pcrc, _mcrc, hcrc = struct.unpack("<4sIQQQIIII", rec)
                    if rbytes != 48 or (zlib.crc32(rec[:44]) != hcrc):
                        if recover:
                            break
                        raise ValueError("corrupt FRM3 header")
                    fmeta_bytes = f.read(msize) if msize else b""
                    poff = f.tell()
                    if len(fmeta_bytes) != msize or (poff + psize > file_len):
                        if recover:
                            break
                        raise ValueError("truncated FRM3 payload")
                    f.seek(psize, os.SEEK_CUR)

                    dng_hdr = default_dng_hdr
                    if dng_hdr is None:
                        fmeta = stock_video.decode_metadata(fmeta_bytes) if fmeta_bytes else None
                        rmeta = None
                        if isinstance(fmeta, dict):
                            rmeta = fmeta if fmeta.get("schema") == raw_media.SCHEMA else fmeta.get("raw_metadata")
                        if rmeta is None and isinstance(self.header.get("metadata"), dict):
                            hm = self.header["metadata"]
                            rmeta = hm if hm.get("schema") == raw_media.SCHEMA else hm.get("raw_metadata")
                        if rmeta is None:
                            raise ValueError(f"Frame {idx} lacks gpr.raw_metadata.v1 calibration; pass --metadata-file")
                        raw_media.validate(rmeta, self.header)
                        dng_hdr = raw_media.build_header(rmeta, self.raw_frame_bytes, "dng")

                    raw_frames.append({
                        "raw_index": idx,
                        "pts_ns": pts_ns,
                        "payload_offset": poff,
                        "payload_size": psize,
                        "dng_header": dng_hdr,
                        "file_size": len(dng_hdr) + self.raw_frame_bytes,
                    })
                    idx += 1

        if not raw_frames:
            raise ValueError(f"No readable frames found in {self.clip_path}")

        self.source_frame_count = len(raw_frames)
        self.padded_dropped_frames = 0
        self.frames = []
        fps_num = max(1, int(self.header.get("fps_num", 24)))
        fps_den = max(1, int(self.header.get("fps_den", 1)))
        period_ns = (1_000_000_000.0 * fps_den) / fps_num

        for i, rf in enumerate(raw_frames):
            if self.pad_drops and i > 0 and period_ns > 0.0:
                prev = raw_frames[i - 1]
                dt = int(rf["pts_ns"]) - int(prev["pts_ns"])
                if dt > 1.6 * period_ns:
                    missing = min(240, max(0, int(round(dt / period_ns)) - 1))
                    for m in range(missing):
                        hold = dict(prev)
                        hold["index"] = len(self.frames)
                        hold["pts_ns"] = int(round(prev["pts_ns"] + (m + 1) * period_ns))
                        hold["is_hold_pad"] = True
                        self.frames.append(hold)
                        self.padded_dropped_frames += 1
            cur = dict(rf)
            cur["index"] = len(self.frames)
            cur["is_hold_pad"] = False
            self.frames.append(cur)

        self._cache = OrderedDict()
        self._cache_lock = threading.Lock()
        self._decode_stats = {"header_only_reads": 0, "pixel_decodes": 0, "cache_hits": 0}

        self.entries = []
        self.by_name = {}
        for fr in self.frames:
            name = f"{fr['index']:06d}.dng"
            entry = {"name": name, "kind": "dng", "frame": fr, "size": fr["file_size"]}
            self.by_name[name] = len(self.entries)
            self.entries.append(entry)

        clip_meta = self.header.get("metadata")
        if stock_look is not None and isinstance(clip_meta, dict) and clip_meta.get("look"):
            amf_bytes = stock_look.to_amf_xml(stock_look.validate(clip_meta["look"])).encode("utf-8")
            self.by_name["clip.amf"] = len(self.entries)
            self.entries.append({"name": "clip.amf", "kind": "static", "data": amf_bytes, "size": len(amf_bytes)})

        wav_sidecar = Path(str(self.clip_path) + ".wav")
        if wav_sidecar.is_file():
            wsize = wav_sidecar.stat().st_size
            for wname in dict.fromkeys(("clip.wav", f"{self.clip_path.stem}.wav")):
                self.by_name[wname] = len(self.entries)
                self.entries.append({"name": wname, "kind": "passthrough", "path": wav_sidecar, "size": wsize})

        sync_sidecar = Path(str(self.clip_path) + ".audio_sync.json")
        if sync_sidecar.is_file():
            self.by_name["audio_sync.json"] = len(self.entries)
            self.entries.append({
                "name": "audio_sync.json", "kind": "passthrough",
                "path": sync_sidecar, "size": sync_sidecar.stat().st_size,
            })

        manifest_bytes = (json.dumps({
            "schema": "gpr.virtual_cinemadng.v1",
            "source_clip": str(self.clip_path),
            "codec": self.header["codec"],
            "width": self.header["width"],
            "height": self.header["height"],
            "sample_bits": self.header["sample_bits"],
            "cfa": self.header["bayer"],
            "fps_num": self.header["fps_num"],
            "fps_den": self.header["fps_den"],
            "source_frames": self.source_frame_count,
            "padded_dropped_frames": self.padded_dropped_frames,
            "frames": len(self.frames),
            "cfr_sync_enabled": self.pad_drops,
            "virtual_dng_bytes_each": self.frames[0]["file_size"],
        }, indent=2) + "\n").encode("utf-8")
        self.by_name["manifest.json"] = len(self.entries)
        self.entries.append({"name": "manifest.json", "kind": "static", "data": manifest_bytes, "size": len(manifest_bytes)})

    def _decode_frame_pixels(self, fr: dict) -> bytes:
        raw_idx = fr["raw_index"]
        with self._cache_lock:
            if raw_idx in self._cache:
                self._cache.move_to_end(raw_idx)
                self._decode_stats["cache_hits"] += 1
                return self._cache[raw_idx]

        res = subprocess.run(
            [
                str(self.render_pipe_bin),
                "--decode-slice", str(self.clip_path),
                "--offset", str(fr["payload_offset"]),
                "--size", str(fr["payload_size"]),
                "--width", str(self.header["width"]),
                "--height", str(self.header["height"]),
                "--sample-bits", str(self.header["sample_bits"]),
                "--cfa", str(self.header["bayer"]),
            ],
            capture_output=True,
        )
        if res.returncode != 0 or len(res.stdout) != self.raw_frame_bytes:
            raise RuntimeError(f"Virtual DNG decode failed for frame {raw_idx}: {res.stderr.decode('utf-8', 'replace')}")
        raw_bytes = res.stdout

        with self._cache_lock:
            self._decode_stats["pixel_decodes"] += 1
            self._cache[raw_idx] = raw_bytes
            self._cache.move_to_end(raw_idx)
            while len(self._cache) > self.cache_frames:
                self._cache.popitem(last=False)
        return raw_bytes

    def read_entry_slice(self, entry_idx: int, offset: int, count: int) -> bytes:
        entry = self.entries[entry_idx]
        fsize = entry["size"]
        if offset >= fsize or count <= 0:
            return b""
        end = min(fsize, offset + count)
        kind = entry["kind"]
        if kind == "static":
            return entry["data"][offset:end]
        if kind == "passthrough":
            with entry["path"].open("rb") as f:
                f.seek(offset)
                return f.read(end - offset)

        fr = entry["frame"]
        hdr = fr["dng_header"]
        hlen = len(hdr)
        if end <= hlen:
            with self._cache_lock:
                self._decode_stats["header_only_reads"] += 1
            return hdr[offset:end]

        raw_pixels = self._decode_frame_pixels(fr)
        if offset >= hlen:
            return raw_pixels[offset - hlen:end - hlen]
        return hdr[offset:hlen] + raw_pixels[0:end - hlen]

    def fattr3(self, is_dir: bool, fileid: int, size: int, nlink: int = None) -> bytes:
        ftype = 2 if is_dir else 1
        mode = 0o555 if is_dir else 0o444
        if nlink is None:
            nlink = (2 + len(self.subdirs)) if is_dir else 1
        sec = int(self.mtime_ns // 1_000_000_000)
        nsec = int(self.mtime_ns % 1_000_000_000)
        return struct.pack(
            ">IIIIIQQIIQQIIIIII",
            ftype, mode, nlink, self.uid, self.gid,
            size, size,
            0, 0,
            0x47564944, fileid,
            sec, nsec, sec, nsec, sec, nsec,
        )


class VirtualCinemaDngReel:
    """Mounts an entire directory / SD card / SSD of .gvid takes as DaVinci-Resolve CinemaDNG subfolders."""

    def __init__(self, reel_dir: Path, render_pipe_bin: Path, metadata_file: Path = None,
                 recover: bool = True, cache_frames: int = 24, pad_drops: bool = True):
        self.reel_dir = reel_dir.resolve()
        self.clip_path = self.reel_dir
        self.render_pipe_bin = render_pipe_bin
        self.cache_frames = max(2, int(cache_frames))
        self.pad_drops = bool(pad_drops)
        self.mtime_ns = self.reel_dir.stat().st_mtime_ns
        self.uid = os.getuid() if hasattr(os, "getuid") else 0
        self.gid = os.getgid() if hasattr(os, "getgid") else 0

        clips = sorted(self.reel_dir.glob("*.gvid"))
        if not clips and (self.reel_dir / "takes").is_dir():
            clips = sorted((self.reel_dir / "takes").glob("*.gvid"))
        if not clips:
            raise ValueError(f"No .gvid clips found in {self.reel_dir}")

        per_clip_cache = max(2, self.cache_frames // max(1, min(len(clips), 6)))
        self.subdirs = []
        self.subdir_by_name = {}
        skipped = []

        for cp in clips:
            try:
                arc = VirtualCinemaDngArchive(
                    cp, render_pipe_bin, metadata_file=metadata_file,
                    recover=recover, cache_frames=per_clip_cache, pad_drops=pad_drops,
                )
            except Exception as exc:
                if recover:
                    skipped.append({"clip": str(cp), "reason": str(exc)})
                    continue
                raise
            tname = cp.stem
            # Deduplicate stem names if takes/ vs root ever collide
            if tname in self.subdir_by_name:
                tname = f"{tname}_{len(self.subdirs)}"
            self.subdir_by_name[tname] = len(self.subdirs)
            self.subdirs.append({"name": tname, "archive": arc})

        if not self.subdirs:
            raise ValueError(f"No readable .gvid clips found in {self.reel_dir}")

        self.header = {"codec": "reel_collection"}
        self.frames = [fr for sd in self.subdirs for fr in sd["archive"].frames]

        reel_summary = {
            "schema": "gpr.virtual_cinemadng_reel.v1",
            "source_dir": str(self.reel_dir),
            "take_count": len(self.subdirs),
            "total_virtual_frames": len(self.frames),
            "cfr_sync_enabled": self.pad_drops,
            "takes": [
                {
                    "folder": sd["name"],
                    "source_clip": str(sd["archive"].clip_path),
                    "codec": sd["archive"].header["codec"],
                    "width": sd["archive"].header["width"],
                    "height": sd["archive"].header["height"],
                    "fps": round(sd["archive"].header["fps_num"] / max(1, sd["archive"].header["fps_den"]), 3),
                    "source_frames": sd["archive"].source_frame_count,
                    "padded_dropped_frames": sd["archive"].padded_dropped_frames,
                    "virtual_frames": len(sd["archive"].frames),
                    "has_wav_audio": ("clip.wav" in sd["archive"].by_name),
                }
                for sd in self.subdirs
            ],
            "skipped_clips": skipped,
        }
        mbytes = (json.dumps(reel_summary, indent=2) + "\n").encode("utf-8")
        self.entries = [{"name": "reel_manifest.json", "kind": "static", "data": mbytes, "size": len(mbytes)}]
        self.by_name = {"reel_manifest.json": 0}

    def read_entry_slice(self, entry_idx: int, offset: int, count: int) -> bytes:
        entry = self.entries[entry_idx]
        if offset >= entry["size"] or count <= 0:
            return b""
        return entry["data"][offset:min(entry["size"], offset + count)]

    def fattr3(self, is_dir: bool, fileid: int, size: int, nlink: int = None) -> bytes:
        ftype = 2 if is_dir else 1
        mode = 0o555 if is_dir else 0o444
        if nlink is None:
            nlink = (2 + len(self.subdirs)) if is_dir else 1
        sec = int(self.mtime_ns // 1_000_000_000)
        nsec = int(self.mtime_ns % 1_000_000_000)
        return struct.pack(
            ">IIIIIQQIIQQIIIIII",
            ftype, mode, nlink, self.uid, self.gid,
            size, size,
            0, 0,
            0x47564944, fileid,
            sec, nsec, sec, nsec, sec, nsec,
        )


ROOT_FH = struct.pack(">II", 1, 0)


class Nfs3LoopbackServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True
    block_on_close = False

    def __init__(self, server_address, archive):
        self.archive = archive
        super().__init__(server_address, Nfs3RpcHandler)


class Nfs3RpcHandler(socketserver.BaseRequestHandler):
    def _recv_exact(self, n: int):
        chunks = []
        rem = n
        while rem > 0:
            b = self.request.recv(rem)
            if not b:
                return None
            chunks.append(b)
            rem -= len(b)
        return b"".join(chunks)

    def _recv_rpc_record(self):
        frags = []
        while True:
            hdr = self._recv_exact(4)
            if not hdr:
                return None
            (val,) = struct.unpack(">I", hdr)
            last = bool(val & 0x80000000)
            length = val & 0x7FFFFFFF
            if length > 4 * 1024 * 1024:
                return None
            payload = self._recv_exact(length)
            if payload is None:
                return None
            frags.append(payload)
            if last:
                return b"".join(frags)

    def _send_rpc_reply(self, xid: int, accept_stat: int, body: bytes = b""):
        msg = struct.pack(">IIIIII", xid, 1, 0, 0, 0, accept_stat) + body
        rec = struct.pack(">I", 0x80000000 | len(msg)) + msg
        self.request.sendall(rec)

    def handle(self):
        arc = self.server.archive
        while True:
            msg = self._recv_rpc_record()
            if msg is None or len(msg) < 24:
                break
            xid, mtype, rpcvers, prog, vers, proc = struct.unpack_from(">IIIIII", msg, 0)
            if mtype != 0 or rpcvers != 2:
                break
            pos = 24
            _, pos = xdr_read_opaque(msg, pos + 4)
            _, pos = xdr_read_opaque(msg, pos + 4)
            args = msg[pos:]

            if prog == 100005 and vers == 3:
                self._handle_mount3(xid, proc, args)
            elif prog == 100003 and vers == 3:
                self._handle_nfs3(xid, proc, args, arc)
            else:
                self._send_rpc_reply(xid, 1)

    def _handle_mount3(self, xid: int, proc: int, args: bytes):
        if proc in (0, 3, 4):
            self._send_rpc_reply(xid, 0)
        elif proc == 1:  # MNT
            body = struct.pack(">I", 0) + xdr_opaque(ROOT_FH) + struct.pack(">III", 2, 0, 1)
            self._send_rpc_reply(xid, 0, body)
        elif proc == 2:
            self._send_rpc_reply(xid, 0, struct.pack(">I", 0))
        elif proc == 5:
            body = struct.pack(">I", 1) + xdr_str("/") + struct.pack(">II", 0, 0)
            self._send_rpc_reply(xid, 0, body)
        else:
            self._send_rpc_reply(xid, 3)

    @staticmethod
    def _sub_fileid(t_idx: int, item_offset: int) -> int:
        return ((t_idx + 1) << 24) | item_offset

    def _resolve_fh(self, fh: bytes, arc):
        """Return (kind, owner_arc, entry_idx, fileid, size, nlink, parent_fh)."""
        if len(fh) != 8:
            return None
        tag, idx = struct.unpack(">II", fh)
        if tag == 1 and idx == 0:
            return ("root_dir", arc, 0, 1, 4096, 2 + len(arc.subdirs), ROOT_FH)
        if tag == 2 and 0 <= idx < len(arc.entries):
            return ("file", arc, idx, idx + 2, arc.entries[idx]["size"], 1, ROOT_FH)
        if tag == 3 and 0 <= idx < len(arc.subdirs):
            sarc = arc.subdirs[idx]["archive"]
            return ("sub_dir", sarc, idx, self._sub_fileid(idx, 1), 4096, 2, ROOT_FH)
        if tag >= 4:
            t_idx = tag - 4
            if 0 <= t_idx < len(arc.subdirs):
                sarc = arc.subdirs[t_idx]["archive"]
                if 0 <= idx < len(sarc.entries):
                    return ("file", sarc, idx, self._sub_fileid(t_idx, idx + 2),
                            sarc.entries[idx]["size"], 1, struct.pack(">II", 3, t_idx))
        return None

    def _handle_nfs3(self, xid: int, proc: int, args: bytes, arc):
        if proc == 0:  # NULL
            self._send_rpc_reply(xid, 0)
            return

        if proc == 1:  # GETATTR
            fh, _ = xdr_read_opaque(args, 0)
            info = self._resolve_fh(fh, arc)
            if not info:
                self._send_rpc_reply(xid, 0, struct.pack(">I", 70))
                return
            kind, oarc, _, fid, sz, nlink, _ = info
            self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + oarc.fattr3(kind != "file", fid, sz, nlink))
            return

        if proc == 3:  # LOOKUP
            dir_fh, p = xdr_read_opaque(args, 0)
            name_b, _ = xdr_read_opaque(args, p)
            name = name_b.decode("utf-8", "replace")
            dinfo = self._resolve_fh(dir_fh, arc)
            if not dinfo or dinfo[0] == "file":
                self._send_rpc_reply(xid, 0, struct.pack(">II", 20, 0))  # NOTDIR
                return
            dkind, darc, dt_idx, dfid, dsz, dnlink, parent_fh = dinfo
            dir_post = struct.pack(">I", 1) + darc.fattr3(True, dfid, dsz, dnlink)

            if name == ".":
                self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + xdr_opaque(dir_fh) + dir_post + dir_post)
                return
            if name == "..":
                pinfo = self._resolve_fh(parent_fh, arc)
                ppost = struct.pack(">I", 1) + pinfo[1].fattr3(True, pinfo[3], pinfo[4], pinfo[5])
                self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + xdr_opaque(parent_fh) + ppost + dir_post)
                return

            if dkind == "root_dir" and name in arc.subdir_by_name:
                t_idx = arc.subdir_by_name[name]
                sarc = arc.subdirs[t_idx]["archive"]
                sfh = struct.pack(">II", 3, t_idx)
                sfid = self._sub_fileid(t_idx, 1)
                spost = struct.pack(">I", 1) + sarc.fattr3(True, sfid, 4096, 2)
                self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + xdr_opaque(sfh) + spost + dir_post)
                return

            eidx = darc.by_name.get(name)
            if eidx is None:
                self._send_rpc_reply(xid, 0, struct.pack(">I", 2) + dir_post)  # NOENT
                return

            if dkind == "root_dir":
                efh = struct.pack(">II", 2, eidx)
                efid = eidx + 2
            else:
                efh = struct.pack(">II", 4 + dt_idx, eidx)
                efid = self._sub_fileid(dt_idx, eidx + 2)
            epost = struct.pack(">I", 1) + darc.fattr3(False, efid, darc.entries[eidx]["size"], 1)
            self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + xdr_opaque(efh) + epost + dir_post)
            return

        if proc == 4:  # ACCESS
            fh, p = xdr_read_opaque(args, 0)
            (req_acc,) = struct.unpack_from(">I", args, p)
            info = self._resolve_fh(fh, arc)
            if not info:
                self._send_rpc_reply(xid, 0, struct.pack(">II", 70, 0))
                return
            kind, oarc, _, fid, sz, nlink, _ = info
            post = struct.pack(">I", 1) + oarc.fattr3(kind != "file", fid, sz, nlink)
            allowed = req_acc & (0x01 | 0x02 | 0x20)
            self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + post + struct.pack(">I", allowed))
            return

        if proc == 6:  # READ
            fh, p = xdr_read_opaque(args, 0)
            offset, count = struct.unpack_from(">QI", args, p)
            info = self._resolve_fh(fh, arc)
            if not info or info[0] != "file":
                self._send_rpc_reply(xid, 0, struct.pack(">II", 21 if info else 70, 0))
                return
            _, oarc, eidx, fid, sz, _, _ = info
            count = min(count, 1024 * 1024)
            data = oarc.read_entry_slice(eidx, offset, count)
            post = struct.pack(">I", 1) + oarc.fattr3(False, fid, sz, 1)
            eof = 1 if (offset + len(data) >= sz) else 0
            body = struct.pack(">I", 0) + post + struct.pack(">II", len(data), eof) + xdr_opaque(data)
            self._send_rpc_reply(xid, 0, body)
            return

        if proc in (16, 17):  # READDIR / READDIRPLUS
            dir_fh, p = xdr_read_opaque(args, 0)
            dinfo = self._resolve_fh(dir_fh, arc)
            if not dinfo or dinfo[0] == "file":
                self._send_rpc_reply(xid, 0, struct.pack(">II", 20, 0))
                return
            dkind, darc, dt_idx, dfid, dsz, dnlink, parent_fh = dinfo
            if proc == 16:
                cookie, _verf, maxcount = struct.unpack_from(">Q8sI", args, p)
            else:
                cookie, _verf, _dircount, maxcount = struct.unpack_from(">Q8sII", args, p)
            maxcount = max(512, min(maxcount, 262144))
            dir_post = struct.pack(">I", 1) + darc.fattr3(True, dfid, dsz, dnlink)

            n_sub = len(arc.subdirs) if dkind == "root_dir" else 0
            total_items = 2 + n_sub + len(darc.entries)
            idx = int(cookie)
            out = bytearray(struct.pack(">I", 0) + dir_post + b"\x00" * 8)

            while idx < total_items:
                if idx == 0:
                    ename, fid, is_d, sz, nlk, efh, earc = ".", dfid, True, 4096, dnlink, dir_fh, darc
                elif idx == 1:
                    pinfo = self._resolve_fh(parent_fh, arc)
                    ename, fid, is_d, sz, nlk, efh, earc = "..", pinfo[3], True, 4096, pinfo[5], parent_fh, pinfo[1]
                elif idx < 2 + n_sub:
                    t_idx = idx - 2
                    sd = arc.subdirs[t_idx]
                    sarc = sd["archive"]
                    ename = sd["name"]
                    fid = self._sub_fileid(t_idx, 1)
                    is_d, sz, nlk = True, 4096, 2
                    efh = struct.pack(">II", 3, t_idx)
                    earc = sarc
                else:
                    e_off = idx - 2 - n_sub
                    e = darc.entries[e_off]
                    ename = e["name"]
                    is_d, sz, nlk = False, e["size"], 1
                    earc = darc
                    if dkind == "root_dir":
                        fid = e_off + 2
                        efh = struct.pack(">II", 2, e_off)
                    else:
                        fid = self._sub_fileid(dt_idx, e_off + 2)
                        efh = struct.pack(">II", 4 + dt_idx, e_off)

                rec = bytearray(struct.pack(">IQ", 1, fid) + xdr_str(ename) + struct.pack(">Q", idx + 1))
                if proc == 17:
                    rec.extend(struct.pack(">I", 1) + earc.fattr3(is_d, fid, sz, nlk))
                    rec.extend(struct.pack(">I", 1) + xdr_opaque(efh))
                if len(out) + len(rec) + 16 > maxcount and idx > int(cookie):
                    break
                out.extend(rec)
                idx += 1

            eof = 1 if idx >= total_items else 0
            out.extend(struct.pack(">II", 0, eof))
            self._send_rpc_reply(xid, 0, bytes(out))
            return

        if proc == 18:  # FSSTAT
            fh, _ = xdr_read_opaque(args, 0)
            info = self._resolve_fh(fh, arc)
            post = (struct.pack(">I", 1) + info[1].fattr3(info[0] != "file", info[3], info[4], info[5])) if info else struct.pack(">I", 0)
            total_b = sum(e["size"] for e in arc.entries) + sum(
                sum(e["size"] for e in sd["archive"].entries) for sd in arc.subdirs
            )
            total_f = len(arc.entries) + 1 + sum(len(sd["archive"].entries) + 1 for sd in arc.subdirs)
            body = struct.pack(">I", 0) + post + struct.pack(">QQQQQQI", total_b, 0, 0, total_f, 0, 0, 3600)
            self._send_rpc_reply(xid, 0, body)
            return

        if proc == 19:  # FSINFO
            fh, _ = xdr_read_opaque(args, 0)
            info = self._resolve_fh(fh, arc)
            post = (struct.pack(">I", 1) + info[1].fattr3(info[0] != "file", info[3], info[4], info[5])) if info else struct.pack(">I", 0)
            body = struct.pack(">I", 0) + post + struct.pack(
                ">IIIIIIIQIII",
                1048576, 65536, 4096, 4096, 4096, 4096, 32768,
                0x7FFFFFFFFFFFFFFF, 0, 1, 0x0007,
            )
            self._send_rpc_reply(xid, 0, body)
            return

        if proc == 20:  # PATHCONF
            fh, _ = xdr_read_opaque(args, 0)
            info = self._resolve_fh(fh, arc)
            post = (struct.pack(">I", 1) + info[1].fattr3(info[0] != "file", info[3], info[4], info[5])) if info else struct.pack(">I", 0)
            body = struct.pack(">I", 0) + post + struct.pack(">IIIIII", 1, 255, 1, 1, 0, 1)
            self._send_rpc_reply(xid, 0, body)
            return

        self._send_rpc_reply(xid, 0, struct.pack(">III", 30, 0, 0))  # NFS3ERR_ROFS


def _webdav_content_type(name: str) -> str:
    low = name.lower()
    if low.endswith(".dng"):
        return "image/x-adobe-dng"
    if low.endswith(".json"):
        return "application/json"
    if low.endswith(".wav"):
        return "audio/wav"
    if low.endswith(".amf") or low.endswith(".xml"):
        return "application/xml"
    return "application/octet-stream"


def _resolve_virtual_path(root_arc, raw_path: str):
    """Resolve a URL/filesystem path against a VirtualCinemaDngArchive or VirtualCinemaDngReel."""
    clean = unquote(raw_path.split("?", 1)[0])
    parts = [p for p in clean.strip("/").split("/") if p]
    if not parts:
        return ("dir", root_arc, None, "/")
    if len(parts) == 1:
        name = parts[0]
        if name in root_arc.subdir_by_name:
            sd = root_arc.subdirs[root_arc.subdir_by_name[name]]
            return ("dir", sd["archive"], None, f"/{quote(name)}/")
        if name in root_arc.by_name:
            idx = root_arc.by_name[name]
            return ("file", root_arc, idx, f"/{quote(name)}")
        return None
    if len(parts) == 2 and parts[0] in root_arc.subdir_by_name:
        sd = root_arc.subdirs[root_arc.subdir_by_name[parts[0]]]
        sub_arc = sd["archive"]
        if parts[1] in sub_arc.by_name:
            idx = sub_arc.by_name[parts[1]]
            return ("file", sub_arc, idx, f"/{quote(parts[0])}/{quote(parts[1])}")
    return None


class WebDavLoopbackServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(self, server_address, archive):
        self.archive = archive
        super().__init__(server_address, WebDavRequestHandler)


class WebDavRequestHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, format, *args):  # noqa: A002
        return

    def _mtime_http(self, arc) -> str:
        return formatdate(arc.mtime_ns / 1_000_000_000.0, usegmt=True)

    def _mtime_iso(self, arc) -> str:
        return time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(arc.mtime_ns / 1_000_000_000.0))

    def _dav_response_xml(self, href: str, is_dir: bool, size: int, arc, name: str = "") -> str:
        res_type = "<D:collection/>" if is_dir else ""
        ctype = "" if is_dir else f"<D:getcontenttype>{_webdav_content_type(name)}</D:getcontenttype>"
        clen = "" if is_dir else f"<D:getcontentlength>{size}</D:getcontentlength>"
        etag = f'"{arc.mtime_ns:x}-{size:x}"'
        return (
            "<D:response>"
            f"<D:href>{xml_escape(href)}</D:href>"
            "<D:propstat><D:prop>"
            f"<D:resourcetype>{res_type}</D:resourcetype>"
            f"{clen}{ctype}"
            f"<D:getlastmodified>{self._mtime_http(arc)}</D:getlastmodified>"
            f"<D:creationdate>{self._mtime_iso(arc)}</D:creationdate>"
            f"<D:getetag>{xml_escape(etag)}</D:getetag>"
            "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat>"
            "</D:response>"
        )

    def do_OPTIONS(self):  # noqa: N802
        self.send_response(200)
        self.send_header("DAV", "1")
        self.send_header("MS-Author-Via", "DAV")
        self.send_header("Allow", "OPTIONS, PROPFIND, HEAD, GET")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_PROPFIND(self):  # noqa: N802
        # Drain any request body (Windows WebClient sends XML propfind bodies)
        cl = int(self.headers.get("Content-Length", "0") or "0")
        if cl > 0:
            self.rfile.read(cl)

        resolved = _resolve_virtual_path(self.server.archive, self.path)
        if resolved is None:
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        kind, arc, idx, href = resolved
        depth = self.headers.get("Depth", "1").strip().lower()
        items = []
        if kind == "dir":
            items.append(self._dav_response_xml(href, True, 0, arc))
            if depth != "0":
                base = href if href.endswith("/") else href + "/"
                for sd in arc.subdirs:
                    items.append(self._dav_response_xml(
                        f"{base}{quote(sd['name'])}/", True, 0, sd["archive"], sd["name"]
                    ))
                for entry in arc.entries:
                    items.append(self._dav_response_xml(
                        f"{base}{quote(entry['name'])}", False, entry["size"], arc, entry["name"]
                    ))
        else:
            entry = arc.entries[idx]
            items.append(self._dav_response_xml(href, False, entry["size"], arc, entry["name"]))

        body = (
            '<?xml version="1.0" encoding="utf-8"?>'
            '<D:multistatus xmlns:D="DAV:">'
            + "".join(items)
            + "</D:multistatus>"
        ).encode("utf-8")
        self.send_response(207, "Multi-Status")
        self.send_header("Content-Type", 'application/xml; charset="utf-8"')
        self.send_header("DAV", "1")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _handle_get_or_head(self, send_body: bool):
        resolved = _resolve_virtual_path(self.server.archive, self.path)
        if resolved is None:
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        kind, arc, idx, _href = resolved
        if kind == "dir":
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return

        entry = arc.entries[idx]
        fsize = entry["size"]
        start, end = 0, fsize - 1
        status = 200
        rng = self.headers.get("Range")
        if rng:
            m = re.match(r"bytes=(\d*)-(\d*)", rng.strip())
            if m:
                s_str, e_str = m.group(1), m.group(2)
                if s_str and e_str:
                    start, end = int(s_str), min(fsize - 1, int(e_str))
                elif s_str:
                    start = int(s_str)
                elif e_str:
                    suffix = int(e_str)
                    start = max(0, fsize - suffix)
                if start >= fsize or start > end:
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{fsize}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                status = 206

        length = max(0, end - start + 1) if fsize > 0 else 0
        self.send_response(status)
        self.send_header("Content-Type", _webdav_content_type(entry["name"]))
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Last-Modified", self._mtime_http(arc))
        self.send_header("ETag", f'"{arc.mtime_ns:x}-{fsize:x}"')
        if status == 206:
            self.send_header("Content-Range", f"bytes {start}-{end}/{fsize}")
        self.send_header("Content-Length", str(length))
        self.end_headers()

        if send_body and length > 0:
            pos = start
            rem = length
            chunk_sz = 262144
            while rem > 0:
                n = min(chunk_sz, rem)
                data = arc.read_entry_slice(idx, pos, n)
                if not data:
                    break
                self.wfile.write(data)
                pos += len(data)
                rem -= len(data)

    def do_HEAD(self):  # noqa: N802
        self._handle_get_or_head(send_body=False)

    def do_GET(self):  # noqa: N802
        self._handle_get_or_head(send_body=True)


def _normalize_win_drive(mountpoint) -> str:
    if mountpoint is None:
        return "*"
    s = str(mountpoint).strip().rstrip("\\/")
    if len(s) == 1 and s.isalpha():
        return s.upper() + ":"
    if len(s) == 2 and s[0].isalpha() and s[1] == ":":
        return s.upper()
    return s


def os_mount_webdav_windows(port: int, mountpoint) -> str:
    drive = _normalize_win_drive(mountpoint)
    url = f"http://127.0.0.1:{port}/"
    cmd = ["net", "use", drive, url]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        msg = (res.stderr or res.stdout).strip()
        raise RuntimeError(
            f"Windows WebDAV mount failed ({res.returncode}): {' '.join(cmd)}\n{msg}\n"
            "Hint: Ensure the Windows WebClient service is running (run 'net start webclient' in an Administrator prompt), "
            "or install WinFsp + 'pip install winfspy' for a native local drive letter."
        )
    if drive == "*":
        m = re.search(r"\b([A-Z]:)\b", res.stdout)
        if m:
            return m.group(1)
    return drive


def os_unmount_webdav_windows(drive: str):
    if not drive or drive == "*":
        return
    subprocess.run(["net", "use", drive, "/delete", "/y"], capture_output=True, text=True)


def _winfsp_available() -> bool:
    if platform.system() != "Windows":
        return False
    try:
        import winfspy  # noqa: F401
        return True
    except Exception:
        return False


def _run_winfsp_server(archive, mountpoint, stop_ev: threading.Event, receipt_cb):
    """Mount VirtualCinemaDngArchive/Reel as a native local Windows drive via WinFsp (winfspy)."""
    from winfspy import BaseFileSystemOperations, FILE_ATTRIBUTE, FileSystem, NTStatusObjectNameNotFound
    from winfspy.plumbing.win32_filetime import filetime_now

    drive = _normalize_win_drive(mountpoint or "Z:")
    if drive == "*":
        drive = "Z:"

    class _GvidWinFspOps(BaseFileSystemOperations):
        def _lookup(self, path_str: str):
            norm = path_str.replace("\\", "/")
            res = _resolve_virtual_path(archive, norm)
            if res is None:
                raise NTStatusObjectNameNotFound()
            return res

        def _info(self, kind, arc, idx):
            ft = int(arc.mtime_ns // 100) + 116444736000000000 if arc.mtime_ns else filetime_now()
            is_dir = (kind == "dir")
            size = 0 if is_dir else arc.entries[idx]["size"]
            attrs = FILE_ATTRIBUTE.FILE_ATTRIBUTE_DIRECTORY if is_dir else FILE_ATTRIBUTE.FILE_ATTRIBUTE_READONLY
            return {
                "file_attributes": attrs,
                "allocation_size": size,
                "file_size": size,
                "creation_time": ft,
                "last_access_time": ft,
                "last_write_time": ft,
                "change_time": ft,
                "index_number": 1 if is_dir else (idx + 2),
            }

        def get_volume_info(self):
            total_b = sum(e["size"] for e in archive.entries) + sum(
                sum(e["size"] for e in sd["archive"].entries) for sd in archive.subdirs
            )
            return {"total_size": max(total_b, 4096), "free_size": 0, "volume_label": "GPR_CinemaDNG"}

        def get_security_by_name(self, file_name):
            kind, arc, idx, _ = self._lookup(file_name)
            info = self._info(kind, arc, idx)
            return info["file_attributes"], None, False

        def open(self, file_name, create_options, granted_access):
            return self._lookup(file_name)

        def close(self, file_context):
            return

        def get_file_info(self, file_context):
            kind, arc, idx, _ = file_context
            return self._info(kind, arc, idx)

        def read(self, file_context, offset, length):
            kind, arc, idx, _ = file_context
            if kind != "file":
                return b""
            return arc.read_entry_slice(idx, offset, length)

        def read_directory(self, file_context, marker):
            kind, arc, _idx, _ = file_context
            if kind != "dir":
                return []
            out = []
            for sd in arc.subdirs:
                item = self._info("dir", sd["archive"], None)
                item["file_name"] = sd["name"]
                out.append(item)
            for i, e in enumerate(arc.entries):
                item = self._info("file", arc, i)
                item["file_name"] = e["name"]
                out.append(item)
            if marker is not None:
                names = [x["file_name"] for x in out]
                if marker in names:
                    out = out[names.index(marker) + 1:]
            return out

    fs = FileSystem(
        drive,
        _GvidWinFspOps(),
        sector_size=512,
        sectors_per_allocation_unit=1,
        volume_creation_time=filetime_now(),
        volume_serial_number=0x47564944,
        file_info_timeout=1000,
        case_sensitive_search=False,
        case_preserved_names=True,
        unicode_on_disk=True,
        read_only_volume=True,
    )
    fs.start()
    try:
        receipt_cb(drive)
        while not stop_ev.is_set():
            time.sleep(0.2)
    finally:
        fs.stop()


def os_mount_nfs(port: int, mountpoint: Path, show_in_finder: bool = False):
    mountpoint = mountpoint.resolve()
    mountpoint.mkdir(parents=True, exist_ok=True)
    sys_name = platform.system()
    if sys_name == "Darwin":
        opts = f"rdonly,nolocks,vers=3,tcp,rsize=65536,soft,timeo=10,retrans=2,port={port},mountport={port}"
        if not show_in_finder:
            opts += ",nobrowse"
        cmd = ["/sbin/mount_nfs", "-o", opts, "127.0.0.1:/", str(mountpoint)]
    else:
        opts = f"ro,nolock,vers=3,tcp,rsize=65536,soft,timeo=10,retrans=2,port={port},mountport={port}"
        cmd = ["mount", "-t", "nfs", "-o", opts, "127.0.0.1:/", str(mountpoint)]
        if hasattr(os, "geteuid") and os.geteuid() != 0:
            cmd = ["sudo", "-n"] + cmd
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"NFS loopback mount failed ({res.returncode}): {' '.join(cmd)}\n{res.stderr.strip()}")


def os_unmount(mountpoint: Path):
    mp = str(mountpoint.resolve())
    sys_name = platform.system()
    if sys_name == "Darwin":
        r = subprocess.run(["/sbin/umount", mp], capture_output=True, text=True)
        if r.returncode != 0:
            r2 = subprocess.run(["/sbin/umount", "-f", mp], capture_output=True, text=True)
            if r2.returncode != 0:
                subprocess.run(["/usr/sbin/diskutil", "unmount", "force", mp], capture_output=True)
    else:
        cmd = ["umount", "-l", mp]
        if hasattr(os, "geteuid") and os.geteuid() != 0:
            cmd = ["sudo", "-n"] + cmd
        subprocess.run(cmd, capture_output=True)


def build_virtual_target(source: Path, render_pipe_bin: Path, metadata_file: Path = None,
                         recover: bool = False, cache_frames: int = 16, pad_drops: bool = None):
    source = source.resolve()
    if source.is_dir():
        use_pad = True if pad_drops is None else bool(pad_drops)
        return VirtualCinemaDngReel(
            source, render_pipe_bin, metadata_file=metadata_file,
            recover=True if recover else True, cache_frames=max(16, cache_frames), pad_drops=use_pad,
        )
    use_pad = False if pad_drops is None else bool(pad_drops)
    return VirtualCinemaDngArchive(
        source, render_pipe_bin, metadata_file=metadata_file,
        recover=recover, cache_frames=cache_frames, pad_drops=use_pad,
    )


def run_mount(clip: Path, mountpoint: Path = None, render_pipe_bin: Path = None,
              metadata_file: Path = None, recover: bool = False,
              cache_frames: int = 16, port: int = 0, serve_only: bool = False,
              ready_file: Path = None, pad_drops: bool = None, show_in_finder: bool = False,
              backend: str = "auto"):
    if render_pipe_bin is not None:
        rp_bin = Path(render_pipe_bin)
    else:
        from gpr_cam import find_binary
        rp_bin = find_binary("gpr_render_pipe", render_pipe_bin)
    arc = build_virtual_target(
        clip, rp_bin, metadata_file=metadata_file,
        recover=recover, cache_frames=cache_frames, pad_drops=pad_drops,
    )

    chosen = (backend or "auto").lower()
    if chosen == "auto":
        if platform.system() == "Windows":
            chosen = "winfsp" if (_winfsp_available() and not serve_only) else "webdav"
        else:
            chosen = "nfs"

    stop_ev = threading.Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            signal.signal(sig, lambda *_: stop_ev.set())
        except Exception:
            pass

    def _emit_receipt(actual_mount, actual_port=None):
        receipt = {
            "schema": "gpr.cam_mount.v1",
            "backend": chosen,
            "mode": "reel" if arc.subdirs else "single_clip",
            "clip": str(arc.clip_path),
            "mountpoint": str(actual_mount) if actual_mount else None,
            "nfs_port": actual_port if chosen == "nfs" else None,
            "webdav_port": actual_port if chosen == "webdav" else None,
            "webdav_url": f"http://127.0.0.1:{actual_port}/" if (chosen == "webdav" and actual_port) else None,
            "serve_only": serve_only,
            "codec": arc.header["codec"],
            "takes": len(arc.subdirs) if arc.subdirs else 1,
            "frames": len(arc.frames),
            "cfr_sync": arc.pad_drops,
            "virtual_files": len(arc.entries) + sum(len(sd["archive"].entries) for sd in arc.subdirs),
            "cache_frames": arc.cache_frames,
        }
        if ready_file:
            ready_file.write_text(json.dumps(receipt, indent=2) + "\n")
        print(json.dumps(receipt), flush=True)

    if chosen == "winfsp":
        if serve_only:
            raise ValueError("--serve-only is not supported with --backend winfsp (use --backend webdav)")
        _run_winfsp_server(arc, mountpoint, stop_ev, lambda drv: _emit_receipt(drv, None))
        return

    if chosen == "webdav":
        srv = WebDavLoopbackServer(("127.0.0.1", port), arc)
    else:
        srv = Nfs3LoopbackServer(("127.0.0.1", port), arc)

    actual_port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    mounted = False
    mounted_win_drive = None
    try:
        if not serve_only:
            if chosen == "webdav":
                if platform.system() == "Windows":
                    mounted_win_drive = os_mount_webdav_windows(actual_port, mountpoint)
                    mounted = True
                else:
                    raise RuntimeError(
                        f"OS mount for --backend webdav is Windows-only; on {platform.system()} use "
                        "--backend nfs (default) or pass --serve-only to expose the loopback WebDAV URL."
                    )
            else:
                if not mountpoint:
                    raise ValueError("mountpoint is required unless --serve-only is set")
                os_mount_nfs(actual_port, mountpoint, show_in_finder=show_in_finder)
                mounted = True

        actual_mp = mounted_win_drive if mounted_win_drive else (mountpoint.resolve() if mountpoint else None)
        _emit_receipt(actual_mp, actual_port)

        while not stop_ev.is_set():
            time.sleep(0.2)
    finally:
        if mounted:
            if mounted_win_drive:
                os_unmount_webdav_windows(mounted_win_drive)
            elif mountpoint:
                os_unmount(mountpoint)
        srv.shutdown()
        srv.server_close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("clip", type=Path, help="Input .gvid clip OR directory/drive of .gvid takes")
    p.add_argument("mountpoint", nargs="?", type=Path, help="Directory (macOS/Linux) or drive letter like Z: (Windows)")
    p.add_argument("--backend", choices=("auto", "nfs", "webdav", "winfsp"), default="auto",
                   help="Virtual filesystem backend: auto (nfs on macOS/Linux; winfsp or webdav on Windows)")
    p.add_argument("--metadata-file", type=Path, help="Optional fallback calibration JSON")
    p.add_argument("--recover", action="store_true", help="Mount verified frame prefix of power-cut .gvid clips")
    p.add_argument("--cfr-sync", dest="cfr_sync", action="store_true", default=None,
                   help="Pad any dropped pts_ns frame gaps with virtual hold frames so audio never drifts")
    p.add_argument("--no-cfr-sync", dest="cfr_sync", action="store_false",
                   help="Disable pts_ns dropped-frame padding even in whole-reel mode")
    p.add_argument("--show-in-finder", action="store_true", help="Expose volume in macOS Finder without nobrowse")
    p.add_argument("--cache-frames", type=int, default=16, help="Max decoded RAW frames cached in RAM")
    p.add_argument("--port", type=int, default=0, help="Loopback TCP port (0 = auto)")
    p.add_argument("--serve-only", action="store_true", help="Run loopback server without calling OS mount")
    p.add_argument("--ready-file", type=Path, help="Write JSON mount receipt once mounted and ready")
    p.add_argument("--render-pipe-bin", type=Path)
    args = p.parse_args()
    run_mount(
        args.clip, args.mountpoint, render_pipe_bin=args.render_pipe_bin,
        metadata_file=args.metadata_file, recover=args.recover,
        cache_frames=args.cache_frames, port=args.port,
        serve_only=args.serve_only, ready_file=args.ready_file,
        pad_drops=args.cfr_sync, show_in_finder=args.show_in_finder,
        backend=args.backend,
    )


if __name__ == "__main__":
    main()
