#!/usr/bin/env python3
"""Zero-copy, zero-dependency Virtual CinemaDNG Mount for single-file .gvid RAW clips.

Exposes any .gvid clip (VC-5, AN01, or BL01) as a read-only virtual folder containing:
  - 000000.dng .. NNNNNN.dng  (calibrated CinemaDNG frames generated on-demand in RAM)
  - clip.amf                  (ACES 2.0 AMF look sidecar if embedded in clip metadata)
  - clip.wav / audio_sync.json (if synchronized audio sidecar is present)
  - manifest.json             (clip metadata & virtual frame table)

Uses a pure-Python stdlib RFC 1813 NFSv3 + MOUNTv3 loopback TCP server, mounting
natively via /sbin/mount_nfs on macOS (zero sudo, zero macFUSE kernel extensions)
or mount -t nfs on Linux.
"""
import argparse
from collections import OrderedDict
import json
import os
from pathlib import Path
import platform
import signal
import socket
import socketserver
import struct
import subprocess
import sys
import threading
import time
import zlib

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import raw_media
import stock_look
import stock_video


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
                 metadata_file: Path = None, recover: bool = False, cache_frames: int = 16):
        self.clip_path = clip_path.resolve()
        self.render_pipe_bin = render_pipe_bin
        self.decoder_bin = decoder_bin
        self.cache_frames = max(1, int(cache_frames))
        self.mtime_ns = self.clip_path.stat().st_mtime_ns
        self.uid = os.getuid() if hasattr(os, "getuid") else 0
        self.gid = os.getgid() if hasattr(os, "getgid") else 0

        ext_meta = stock_video.decode_metadata(metadata_file.read_bytes()) if metadata_file else None

        self.frames = []
        with self.clip_path.open("rb") as f:
            self.header = stock_video.read_header(f)
            w = self.header["width"]
            h = self.header["height"]
            bits = self.header["sample_bits"]
            cfa = self.header["bayer"]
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
                    magic, ver, rbytes, fidx, pts_ns, psize, flags = struct.unpack("<4sHHQQQI", rec_hdr)
                    if magic != b"FRM2":
                        raise ValueError("bad FRM2 magic")
                    poff = f.tell()
                    f.seek(psize, os.SEEK_CUR)
                    if ext_meta is None:
                        raise ValueError("GVID v2 clip requires --metadata-file for DNG tags")
                    raw_media.validate(ext_meta, self.header)
                    dng_hdr = raw_media.build_header(ext_meta, self.raw_frame_bytes, "dng")
                    self.frames.append({
                        "index": idx,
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
                    _, rbytes, fidx, pts_ns, psize, msize, pcrc, mcrc, hcrc = struct.unpack("<4sIQQQIIII", rec)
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

                    self.frames.append({
                        "index": idx,
                        "pts_ns": pts_ns,
                        "payload_offset": poff,
                        "payload_size": psize,
                        "dng_header": dng_hdr,
                        "file_size": len(dng_hdr) + self.raw_frame_bytes,
                    })
                    idx += 1

        if not self.frames:
            raise ValueError(f"No readable frames found in {self.clip_path}")

        self._cache = OrderedDict()
        self._cache_lock = threading.Lock()
        self._decode_stats = {"header_only_reads": 0, "pixel_decodes": 0, "cache_hits": 0}

        # Build virtual directory table: entries[k] -> fileid = k + 2
        self.entries = []
        self.by_name = {}
        for fr in self.frames:
            name = f"{fr['index']:06d}.dng"
            entry = {"name": name, "kind": "dng", "frame": fr, "size": fr["file_size"]}
            self.by_name[name] = len(self.entries)
            self.entries.append(entry)

        clip_meta = self.header.get("metadata")
        if isinstance(clip_meta, dict) and clip_meta.get("look"):
            amf_bytes = stock_look.to_amf_xml(stock_look.validate(clip_meta["look"])).encode("utf-8")
            self.by_name["clip.amf"] = len(self.entries)
            self.entries.append({"name": "clip.amf", "kind": "static", "data": amf_bytes, "size": len(amf_bytes)})

        for suffix, vname in ((".wav", "clip.wav"), (".audio_sync.json", "audio_sync.json")):
            sidecar = Path(str(self.clip_path) + suffix)
            if sidecar.is_file():
                self.by_name[vname] = len(self.entries)
                self.entries.append({"name": vname, "kind": "passthrough", "path": sidecar, "size": sidecar.stat().st_size})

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
            "frames": len(self.frames),
            "virtual_dng_bytes_each": self.frames[0]["file_size"],
        }, indent=2) + "\n").encode("utf-8")
        self.by_name["manifest.json"] = len(self.entries)
        self.entries.append({"name": "manifest.json", "kind": "static", "data": manifest_bytes, "size": len(manifest_bytes)})

    def _decode_frame_pixels(self, fr: dict) -> bytes:
        idx = fr["index"]
        with self._cache_lock:
            if idx in self._cache:
                self._cache.move_to_end(idx)
                self._decode_stats["cache_hits"] += 1
                return self._cache[idx]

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
            raise RuntimeError(f"Virtual DNG decode failed for frame {idx}: {res.stderr.decode('utf-8', 'replace')}")
        raw_bytes = res.stdout

        with self._cache_lock:
            self._decode_stats["pixel_decodes"] += 1
            self._cache[idx] = raw_bytes
            self._cache.move_to_end(idx)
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

        # Virtual DNG: [0 .. hdr_len) is precomputed TIFF header; [hdr_len .. fsize) is decoded Bayer pixels!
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

    def fattr3(self, is_dir: bool, fileid: int, size: int) -> bytes:
        ftype = 2 if is_dir else 1
        mode = 0o555 if is_dir else 0o444
        nlink = 2 if is_dir else 1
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

    def __init__(self, server_address, archive: VirtualCinemaDngArchive):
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
            # Skip auth cred & verf
            _, pos = xdr_read_opaque(msg, pos + 4)
            _, pos = xdr_read_opaque(msg, pos + 4)
            args = msg[pos:]

            if prog == 100005 and vers == 3:
                self._handle_mount3(xid, proc, args)
            elif prog == 100003 and vers == 3:
                self._handle_nfs3(xid, proc, args, arc)
            else:
                self._send_rpc_reply(xid, 1)  # PROG_UNAVAIL

    def _handle_mount3(self, xid: int, proc: int, args: bytes):
        if proc == 0 or proc == 3 or proc == 4:  # NULL, UMNT, UMNTALL
            self._send_rpc_reply(xid, 0)
        elif proc == 1:  # MNT
            body = struct.pack(">I", 0) + xdr_opaque(ROOT_FH) + struct.pack(">III", 2, 0, 1)
            self._send_rpc_reply(xid, 0, body)
        elif proc == 2:  # DUMP
            self._send_rpc_reply(xid, 0, struct.pack(">I", 0))
        elif proc == 5:  # EXPORT
            body = struct.pack(">I", 1) + xdr_str("/") + struct.pack(">II", 0, 0)
            self._send_rpc_reply(xid, 0, body)
        else:
            self._send_rpc_reply(xid, 3)  # PROC_UNAVAIL

    def _resolve_fh(self, fh: bytes, arc: VirtualCinemaDngArchive):
        if len(fh) != 8:
            return None
        kind, idx = struct.unpack(">II", fh)
        if kind == 1 and idx == 0:
            return ("dir", 0, 1, 4096)
        if kind == 2 and 0 <= idx < len(arc.entries):
            return ("file", idx, idx + 2, arc.entries[idx]["size"])
        return None

    def _handle_nfs3(self, xid: int, proc: int, args: bytes, arc: VirtualCinemaDngArchive):
        if proc == 0:  # NULL
            self._send_rpc_reply(xid, 0)
            return

        if proc == 1:  # GETATTR
            fh, _ = xdr_read_opaque(args, 0)
            info = self._resolve_fh(fh, arc)
            if not info:
                self._send_rpc_reply(xid, 0, struct.pack(">I", 70))  # NFS3ERR_STALE
                return
            self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + arc.fattr3(info[0] == "dir", info[2], info[3]))
            return

        if proc == 3:  # LOOKUP
            dir_fh, p = xdr_read_opaque(args, 0)
            name_b, _ = xdr_read_opaque(args, p)
            name = name_b.decode("utf-8", "replace")
            if dir_fh != ROOT_FH:
                self._send_rpc_reply(xid, 0, struct.pack(">II", 20, 0))  # NOTDIR
                return
            dir_post = struct.pack(">I", 1) + arc.fattr3(True, 1, 4096)
            if name in (".", ".."):
                self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + xdr_opaque(ROOT_FH) + dir_post + dir_post)
                return
            eidx = arc.by_name.get(name)
            if eidx is None:
                self._send_rpc_reply(xid, 0, struct.pack(">I", 2) + dir_post)  # NOENT
                return
            efh = struct.pack(">II", 2, eidx)
            epost = struct.pack(">I", 1) + arc.fattr3(False, eidx + 2, arc.entries[eidx]["size"])
            self._send_rpc_reply(xid, 0, struct.pack(">I", 0) + xdr_opaque(efh) + epost + dir_post)
            return

        if proc == 4:  # ACCESS
            fh, p = xdr_read_opaque(args, 0)
            (req_acc,) = struct.unpack_from(">I", args, p)
            info = self._resolve_fh(fh, arc)
            if not info:
                self._send_rpc_reply(xid, 0, struct.pack(">II", 70, 0))
                return
            post = struct.pack(">I", 1) + arc.fattr3(info[0] == "dir", info[2], info[3])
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
            count = min(count, 1024 * 1024)
            data = arc.read_entry_slice(info[1], offset, count)
            post = struct.pack(">I", 1) + arc.fattr3(False, info[2], info[3])
            eof = 1 if (offset + len(data) >= info[3]) else 0
            body = struct.pack(">I", 0) + post + struct.pack(">II", len(data), eof) + xdr_opaque(data)
            self._send_rpc_reply(xid, 0, body)
            return

        if proc == 16 or proc == 17:  # READDIR / READDIRPLUS
            dir_fh, p = xdr_read_opaque(args, 0)
            if dir_fh != ROOT_FH:
                self._send_rpc_reply(xid, 0, struct.pack(">II", 20, 0))
                return
            if proc == 16:
                cookie, verf, maxcount = struct.unpack_from(">Q8sI", args, p)
            else:
                cookie, verf, _dircount, maxcount = struct.unpack_from(">Q8sII", args, p)
            maxcount = max(512, min(maxcount, 262144))
            dir_post = struct.pack(">I", 1) + arc.fattr3(True, 1, 4096)

            total_items = 2 + len(arc.entries)
            idx = int(cookie)
            out = bytearray(struct.pack(">I", 0) + dir_post + b"\x00" * 8)
            while idx < total_items:
                if idx == 0:
                    ename, fid, is_d, sz, efh = ".", 1, True, 4096, ROOT_FH
                elif idx == 1:
                    ename, fid, is_d, sz, efh = "..", 1, True, 4096, ROOT_FH
                else:
                    e = arc.entries[idx - 2]
                    ename, fid, is_d, sz, efh = e["name"], idx, False, e["size"], struct.pack(">II", 2, idx - 2)

                rec = bytearray(struct.pack(">IQ", 1, fid) + xdr_str(ename) + struct.pack(">Q", idx + 1))
                if proc == 17:
                    rec.extend(struct.pack(">I", 1) + arc.fattr3(is_d, fid, sz))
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
            post = (struct.pack(">I", 1) + arc.fattr3(info[0] == "dir", info[2], info[3])) if info else struct.pack(">I", 0)
            total_b = sum(e["size"] for e in arc.entries)
            body = struct.pack(">I", 0) + post + struct.pack(">QQQQQQI", total_b, 0, 0, len(arc.entries) + 1, 0, 0, 3600)
            self._send_rpc_reply(xid, 0, body)
            return

        if proc == 19:  # FSINFO
            fh, _ = xdr_read_opaque(args, 0)
            info = self._resolve_fh(fh, arc)
            post = (struct.pack(">I", 1) + arc.fattr3(info[0] == "dir", info[2], info[3])) if info else struct.pack(">I", 0)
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
            post = (struct.pack(">I", 1) + arc.fattr3(info[0] == "dir", info[2], info[3])) if info else struct.pack(">I", 0)
            body = struct.pack(">I", 0) + post + struct.pack(">IIIIII", 1, 255, 1, 1, 0, 1)
            self._send_rpc_reply(xid, 0, body)
            return

        # Read-only rejection for mutating calls (SETATTR, WRITE, CREATE, REMOVE, etc.)
        self._send_rpc_reply(xid, 0, struct.pack(">III", 30, 0, 0))  # NFS3ERR_ROFS


def os_mount_nfs(port: int, mountpoint: Path):
    mountpoint = mountpoint.resolve()
    mountpoint.mkdir(parents=True, exist_ok=True)
    sys_name = platform.system()
    if sys_name == "Darwin":
        opts = f"rdonly,nolocks,vers=3,tcp,rsize=65536,soft,timeo=10,retrans=2,port={port},mountport={port},nobrowse"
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


def run_mount(clip: Path, mountpoint: Path = None, render_pipe_bin: Path = None,
              metadata_file: Path = None, recover: bool = False,
              cache_frames: int = 16, port: int = 0, serve_only: bool = False,
              ready_file: Path = None):
    from gpr_cam import find_binary
    rp_bin = find_binary("gpr_render_pipe", render_pipe_bin)
    arc = VirtualCinemaDngArchive(
        clip, rp_bin, metadata_file=metadata_file, recover=recover, cache_frames=cache_frames,
    )
    srv = Nfs3LoopbackServer(("127.0.0.1", port), arc)
    actual_port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    mounted = False
    stop_ev = threading.Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: stop_ev.set())

    try:
        if not serve_only:
            if not mountpoint:
                raise ValueError("mountpoint is required unless --serve-only is set")
            os_mount_nfs(actual_port, mountpoint)
            mounted = True

        receipt = {
            "schema": "gpr.cam_mount.v1",
            "clip": str(arc.clip_path),
            "mountpoint": str(mountpoint.resolve()) if mountpoint else None,
            "nfs_port": actual_port,
            "serve_only": serve_only,
            "codec": arc.header["codec"],
            "frames": len(arc.frames),
            "virtual_files": len(arc.entries),
            "cache_frames": arc.cache_frames,
        }
        if ready_file:
            ready_file.write_text(json.dumps(receipt, indent=2) + "\n")
        print(json.dumps(receipt), flush=True)

        while not stop_ev.is_set():
            time.sleep(0.2)
    finally:
        if mounted and mountpoint:
            os_unmount(mountpoint)
        srv.shutdown()
        srv.server_close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("clip", type=Path, help="Input .gvid clip")
    p.add_argument("mountpoint", nargs="?", type=Path, help="Directory to mount virtual CinemaDNG folder onto")
    p.add_argument("--metadata-file", type=Path, help="Optional fallback calibration JSON")
    p.add_argument("--recover", action="store_true", help="Mount verified frame prefix of a power-cut .gvid")
    p.add_argument("--cache-frames", type=int, default=16, help="Max decoded RAW frames cached in RAM")
    p.add_argument("--port", type=int, default=0, help="Loopback TCP port (0 = auto)")
    p.add_argument("--serve-only", action="store_true", help="Run loopback NFSv3 server without calling OS mount")
    p.add_argument("--ready-file", type=Path, help="Write JSON mount receipt once mounted and ready")
    p.add_argument("--render-pipe-bin", type=Path)
    args = p.parse_args()
    run_mount(
        args.clip, args.mountpoint, render_pipe_bin=args.render_pipe_bin,
        metadata_file=args.metadata_file, recover=args.recover,
        cache_frames=args.cache_frames, port=args.port,
        serve_only=args.serve_only, ready_file=args.ready_file,
    )


if __name__ == "__main__":
    main()
