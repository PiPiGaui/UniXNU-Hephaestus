#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract the four Adreno 840v2 (gen80200) firmware files from a local backup.

Read-only, standard library only. Input is the ArmadaOS Freedom 9008 global
backup ZIP (the same archive used for factory restore), or a raw `super`
image; the script reads super -> vendor_a (ext4) -> /firmware/gen80200_* and
writes the four files to the Git-ignored .cache/firmware/ directory.

The expected SHA-256 values are read from proprietary-files.txt and checked
before anything is written, so a wrong firmware baseline (for example TB324ZC
wuji files) is rejected instead of silently accepted.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import struct
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NAMES = ("gen80200_gmu.bin", "gen80200_sqe.fw", "gen80200_aqe.fw", "gen80200_zap.mbn")

# ---- liblp (Android super metadata) --------------------------------------

def find_super(manifest: dict) -> dict:
    for region in manifest.get("regions", []):
        if region.get("partitionName") == "super":
            return region
    raise SystemExit("no super partition in backup manifest")


class SuperReader:
    """Random-access reader over the super region stored as gzip chunks in the ZIP."""

    def __init__(self, zf: zipfile.ZipFile, region: dict):
        self.zf = zf
        self.chunks = region["chunks"]
        self.chunk_size = self.chunks[0]["rawBytes"]
        self.cache: dict[int, bytes] = {}

    def read(self, off: int, n: int) -> bytes:
        out = bytearray()
        while n > 0:
            ci, co = divmod(off, self.chunk_size)
            if ci not in self.cache:
                chunk = self.chunks[ci]
                if chunk["offsetBytes"] != ci * self.chunk_size:
                    raise SystemExit(f"unexpected chunk layout at #{ci}")
                raw = gzip.decompress(self.zf.read(chunk["fileName"]))
                if len(raw) != chunk["rawBytes"]:
                    raise SystemExit(f"short chunk #{ci}: {len(raw)} != {chunk['rawBytes']}")
                if len(self.cache) >= 2:
                    self.cache.pop(next(iter(self.cache)))
                self.cache[ci] = raw
            buf = self.cache[ci]
            take = min(n, len(buf) - co)
            out += buf[co:co + take]
            off += take
            n -= take
        return bytes(out)


def super_partitions(sr: SuperReader) -> dict[str, tuple[int, int]]:
    geo = sr.read(4096, 52)
    magic, struct_size, _sum = struct.unpack_from("<II32s", geo, 0)
    if magic != 0x616C4467 or struct_size < 52:
        raise SystemExit("not an Android super image (bad geometry)")
    max_size, slot_count, block_size = struct.unpack_from("<III", geo, 40)
    del block_size
    if slot_count == 0 or max_size == 0:
        raise SystemExit("invalid super geometry")
    md_off = 4096 * 3
    md = sr.read(md_off, max_size)
    magic, major, minor, hdr_size = struct.unpack_from("<IHHI", md, 0)
    if magic != 0x414C5030 or major != 10:
        raise SystemExit("not an liblp metadata header")
    tables_size = struct.unpack_from("<I", md, 44)[0]
    hdr = md[:hdr_size + tables_size]

    def desc(at: int) -> tuple[int, int, int]:
        off, num, size = struct.unpack_from("<III", hdr, at)
        return hdr_size + off, num, size

    parts_off, parts_num, parts_size = desc(80)
    exts_off, exts_num, exts_size = desc(92)
    parts = hdr[parts_off:parts_off + parts_num * parts_size]
    exts = hdr[exts_off:exts_off + exts_num * exts_size]
    result: dict[str, tuple[int, int]] = {}
    for i in range(parts_num):
        e = parts[i * parts_size:(i + 1) * parts_size]
        name = e[:36].split(b"\x00", 1)[0].decode()
        _attrs, first, count, _group = struct.unpack_from("<IIII", e, 36)
        start = length = None
        for k in range(count):
            ee = exts[(first + k) * exts_size:(first + k + 1) * exts_size]
            num_sectors, target_type, target_data, _src = struct.unpack_from("<QIQI", ee, 0)
            if target_type != 0:
                raise SystemExit(f"{name}: non-linear extent not supported")
            if start is None:
                start = target_data * 512
                length = num_sectors * 512
            elif start + length != target_data * 512:
                raise SystemExit(f"{name}: non-contiguous extents not supported")
            else:
                length += num_sectors * 512
        if start is not None:
            result[name] = (start, length)
    return result


# ---- minimal read-only ext4 (extent-based files) --------------------------

class Ext4:
    def __init__(self, reader, base: int, length: int):
        self.reader = reader
        self.base = base
        self.length = length
        sb = self.read(1024, 1024)
        if struct.unpack_from("<H", sb, 0x38)[0] != 0xEF53:
            raise SystemExit("vendor_a is not ext4")
        self.block_size = 1024 << struct.unpack_from("<I", sb, 0x18)[0]
        self.inodes_per_group = struct.unpack_from("<I", sb, 0x28)[0]
        self.inode_size = struct.unpack_from("<H", sb, 0x58)[0] or 128
        self.first_data_block = struct.unpack_from("<I", sb, 0x14)[0]
        self.desc_size = struct.unpack_from("<H", sb, 0xFE)[0]
        if self.desc_size < 32:
            self.desc_size = 32
        self.gd_off = (self.first_data_block + 1) * self.block_size

    def read(self, off: int, n: int) -> bytes:
        if off + n > self.length:
            raise SystemExit("read beyond partition")
        return self.reader.read(self.base + off, n)

    def inode_table(self, group: int) -> int:
        gd = self.read(self.gd_off + group * self.desc_size, self.desc_size)
        lo = struct.unpack_from("<I", gd, 8)[0]
        hi = struct.unpack_from("<I", gd, 40)[0] if self.desc_size >= 64 else 0
        return (hi << 32) | lo

    def inode(self, ino: int) -> bytes:
        group, index = divmod(ino - 1, self.inodes_per_group)
        off = self.inode_table(group) * self.block_size + index * self.inode_size
        return self.read(off, self.inode_size)

    def extent_map(self, raw: bytes) -> list[tuple[int, int, int]]:
        flags = struct.unpack_from("<I", raw, 32)[0]
        if not flags & 0x80000:
            raise SystemExit("inode without extents is not supported")
        out: list[tuple[int, int, int]] = []

        def walk(node: bytes) -> None:
            magic, entries, _max, depth = struct.unpack_from("<HHHH", node, 0)
            if magic != 0xF30A:
                raise SystemExit("bad extent header")
            for i in range(entries):
                off = 12 + i * 12
                if depth == 0:
                    lb, ln, hi, lo = struct.unpack_from("<IHHI", node, off)
                    if ln > 32768:
                        continue  # unwritten extent
                    out.append((lb, ln, (hi << 32) | lo))
                else:
                    _lb, lo, hi = struct.unpack_from("<IIH", node, off)
                    walk(self.read(((hi << 32) | lo) * self.block_size, self.block_size))

        walk(raw[40:100])
        out.sort()
        return out

    def file_data(self, ino: int) -> bytes:
        raw = self.inode(ino)
        size = struct.unpack_from("<I", raw, 4)[0] | (struct.unpack_from("<I", raw, 108)[0] << 32)
        buf = bytearray()
        for lb, ln, pb in self.extent_map(raw):
            pos = lb * self.block_size
            if pos > len(buf):
                buf += b"\x00" * (pos - len(buf))
            buf += self.read(pb * self.block_size, ln * self.block_size)
        return bytes(buf[:size])

    def listdir(self, ino: int = 2) -> dict[str, int]:
        data = self.file_data(ino)
        out: dict[str, int] = {}
        off = 0
        while off + 8 <= len(data):
            child = struct.unpack_from("<I", data, off)[0]
            rec_len = struct.unpack_from("<H", data, off + 4)[0]
            if rec_len < 8 or off + rec_len > len(data):
                break
            name_len = data[off + 6]
            name = data[off + 8:off + 8 + name_len].decode(errors="replace")
            if child and name not in (".", ".."):
                out[name] = child
            off += rec_len
        return out

    def lookup(self, path: str) -> int:
        ino = 2
        for comp in path.strip("/").split("/"):
            ents = self.listdir(ino)
            if comp not in ents:
                raise KeyError(comp)
            ino = ents[comp]
        return ino


def expected_hashes(path: Path) -> dict[str, str]:
    wanted: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("#") or "|" not in line:
            continue
        name, _src, sha, _consumer = [p.strip() for p in line.split("|")]
        if name.startswith("firmware/"):
            wanted[Path(name).name] = sha.lower()
    return wanted


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--backup", required=True, help="ArmadaOS 9008 global backup ZIP")
    ap.add_argument("--out", default=str(ROOT / ".cache/firmware"), help="output directory (default: .cache/firmware)")
    ap.add_argument("--manifest", default=str(ROOT / "proprietary-files.txt"), help="expected SHA-256 manifest")
    args = ap.parse_args()

    wanted = expected_hashes(Path(args.manifest))
    missing = [n for n in NAMES if n not in wanted]
    if missing:
        raise SystemExit(f"manifest lacks {missing}")

    with zipfile.ZipFile(args.backup) as zf:
        manifest = json.loads(zf.read("manifest.json"))
        identity = manifest.get("identity", {})
        print(f"backup identity: {identity.get('model')} {identity.get('androidSerial', '')} firmware={identity.get('firmwareDisplayId')}")
        sr = SuperReader(zf, find_super(manifest))
        parts = super_partitions(sr)
        if "vendor_a" not in parts:
            raise SystemExit("super has no vendor_a")
        base, length = parts["vendor_a"]
        fs = Ext4(sr, base, length)
        fw_dir = fs.listdir(fs.lookup("firmware"))
        out = Path(args.out)
        blobs: dict[str, bytes] = {}
        for name in NAMES:
            if name not in fw_dir:
                raise SystemExit(f"vendor_a:/firmware/{name} not found")
            blobs[name] = fs.file_data(fw_dir[name])
            digest = hashlib.sha256(blobs[name]).hexdigest()
            if digest != wanted[name]:
                raise SystemExit(f"{name}: sha256 {digest} != manifest {wanted[name]}")
        out.mkdir(parents=True, exist_ok=True)
        for name in NAMES:
            (out / name).write_bytes(blobs[name])
            print(f"{name:20s} {len(blobs[name]):>8d} bytes  sha256={wanted[name]}  -> {out / name}")
    print("OK: 4 firmware files extracted and verified against proprietary-files.txt")
    return 0


if __name__ == "__main__":
    sys.exit(main())
