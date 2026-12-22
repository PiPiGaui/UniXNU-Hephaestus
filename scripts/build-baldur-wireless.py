#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR WCN7860 Wi-Fi 7 (Peach 17cb:110e) & Bluetooth 6.0 (Brahma QUP3 SE5)
kernel driver archive (libBaldurWireless.a).

Requires `build-baldur-ath12k.py` and `build-baldur-qca-bluetooth.py` to run first
so `build/baldur-ath12k/include` and `build/baldur-qca-bluetooth/include` exist.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from baldur_archive_util import (
    build_compile_cmd,
    coalesce_weak_for_fixup_chains,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)


def main() -> None:
    device, tree, framework, _ = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_rec = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_rec = load_compile_record(tree, "osfmk/DEVELOPMENT/startup.o.json")

    ath12k_inc = tree / "build/baldur-ath12k/include"
    qbt_inc = tree / "build/baldur-qca-bluetooth/include"
    if not (ath12k_inc / "nw_abi.h").is_file():
        raise SystemExit(f"Missing {ath12k_inc / 'nw_abi.h'} (run build-baldur-ath12k.py first)")
    if not (qbt_inc / "qbt.h").is_file():
        raise SystemExit(f"Missing {qbt_inc / 'qbt.h'} (run build-baldur-qca-bluetooth.py first)")

    output = tree / "build/baldur-wireless"
    output.mkdir(parents=True, exist_ok=True)

    src_dir = device / "package/BaldurWireless"
    pkg_dir = device / "package"
    ipc_dir = device / "package/BaldurPlatformIpc"
    xnu_work = tree / ".cache/xnu-work"
    includes = [
        src_dir,
        pkg_dir,
        ipc_dir,
        ath12k_inc,
        qbt_inc,
        xnu_work / "bsd",
        xnu_work / "osfmk",
        xnu_work / "libkern",
    ]

    sources = [
        (src_dir / "wuji_wifi_proto.c", True, ["-Oz"]),
        (src_dir / "wuji_wifi_dma.c", True, ["-Oz"]),
        (src_dir / "wuji_bt_proto.c", True, ["-Oz"]),
        (src_dir / "BaldurWirelessGlue.cpp", False, ["-Oz"]),
        (src_dir / "wuji_wifi_pcie.cpp", False, ["-Oz"]),
        (src_dir / "wuji_wifi_stage2.cpp", False, ["-Oz"]),
        (src_dir / "wuji_wifi_net.cpp", False, ["-Oz"]),
        (src_dir / "wuji_bt.cpp", False, ["-Oz"]),
    ]

    objects: list[Path] = []
    for path, is_c, extra in sources:
        rec = c_rec if is_c else cxx_rec
        obj = output / f"{path.stem}.o"
        cmd = build_compile_cmd(rec, path, obj, includes, extra, c_only=is_c)
        res = subprocess.run(cmd, cwd=rec["directory"], text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), path.name)
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects)
    archive = output / "libBaldurWireless.a"
    pack_archive_and_invalidate(tree, archive, objects)
    print(f"Built {archive} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
