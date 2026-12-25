#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inject locally extracted TB323FU /vendor/firmware blobs into an NGPUADD2 addon.

Pure Python standard-library tool (works identically on Windows, macOS, and Linux).
Zero proprietary firmware is ever committed to git; run this locally against the
device's own extracted firmware directory:
  - gen80200_gmu.bin
  - gen80200_sqe.fw
  - gen80200_aqe.fw
  - gen80200_zap.mbn
  - novatek_ts_fw.bin
  - aw882xx_acf.bin
"""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
import zlib
from pathlib import Path

BOARD_FW_NAMES = (
    "gen80200_gmu.bin",
    "gen80200_sqe.fw",
    "gen80200_aqe.fw",
    "gen80200_zap.mbn",
    "novatek_ts_fw.bin",
    "aw882xx_acf.bin",
    "vpu40_2v.mbn",
)


def pad8(data: bytes) -> bytes:
    return data + bytes(-len(data) % 8)


def inject_ngpuadd2(addon_in: Path, fw_dir: Path, addon_out: Path) -> int:
    raw = addon_in.read_bytes()
    if len(raw) < 24 or raw[:8] != b"NGPUADD2":
        raise SystemExit(f"ERROR: invalid NGPUADD2 magic in {addon_in}")
    count, _reserved, total_bytes = struct.unpack_from("<IIQ", raw, 8)
    if total_bytes < 24 or total_bytes > len(raw):
        raise SystemExit(f"ERROR: malformed NGPUADD2 length {total_bytes} (file {len(raw)})")

    replace_names = {f"firmware/{name}" for name in BOARD_FW_NAMES}
    entries: list[tuple[str, int, int, bytes]] = []
    cursor = 24
    for idx in range(count):
        if cursor + 24 > total_bytes:
            raise SystemExit(f"ERROR: truncated NGPUADD2 header at entry {idx}")
        name_len, mode, raw_size, packed_size = struct.unpack_from("<IIQQ", raw, cursor)
        cursor += 24
        name_pad = (name_len + 7) & ~7
        packed_pad = (packed_size + 7) & ~7
        if cursor + name_pad + packed_pad > total_bytes:
            raise SystemExit(f"ERROR: truncated NGPUADD2 payload at entry {idx}")
        name = raw[cursor : cursor + name_len].split(b"\x00", 1)[0].decode("utf-8")
        cursor += name_pad
        packed = raw[cursor : cursor + packed_size]
        cursor += packed_pad
        if name in replace_names:
            continue
        entries.append((name, mode, raw_size, packed))

    added = 0
    for fname in BOARD_FW_NAMES:
        p = fw_dir / fname
        if not p.is_file():
            print(f"[!] Optional firmware absent, skipping: {p}", file=sys.stderr)
            continue
        blob = p.read_bytes()
        packed = zlib.compress(blob, 9)
        digest = hashlib.sha256(blob).hexdigest()
        entries.append((f"firmware/{fname}", 0o644, len(blob), packed))
        added += 1
        print(f"[+] firmware/{fname:20s} raw={len(blob):>8d} B  z={len(packed):>7d} B  sha256={digest}")

    if added == 0:
        raise SystemExit(f"ERROR: no recognized TB323FU firmware files found in {fw_dir}")

    body = bytearray()
    for name, mode, raw_size, packed in entries:
        encoded = name.encode("utf-8") + b"\x00"
        if len(encoded) > 160 or ".." in name.split("/") or name.startswith("/"):
            raise SystemExit(f"ERROR: invalid NGPUADD2 entry path: {name}")
        body += (
            struct.pack("<IIQQ", len(encoded), mode, raw_size, len(packed))
            + pad8(encoded)
            + pad8(packed)
        )

    merged = b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + bytes(body)
    addon_out.parent.mkdir(parents=True, exist_ok=True)
    addon_out.write_bytes(merged)
    print(f"[OK] Wrote {addon_out} ({len(entries)} entries, {len(merged)} B, injected {added}/{len(BOARD_FW_NAMES)} blobs)")
    return added


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--addon", type=Path, required=True, help="Input NGPUADD2 file (kernel.macho.gpuaddon)")
    ap.add_argument("--fw-dir", type=Path, required=True, help="Local directory containing extracted /vendor/firmware blobs")
    ap.add_argument("--out", type=Path, required=True, help="Output NGPUADD2 path")
    args = ap.parse_args()
    inject_ngpuadd2(args.addon, args.fw_dir, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
