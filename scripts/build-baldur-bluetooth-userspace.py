#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage signed Baldur Bluetooth userspace services (bluetoothd + BlueTool + capability lib)
for the macOS 27.3 / iPadOS 27 Data addon.

Zero proprietary firmware blobs are staged: Baldur loads WCN7860 Brahma firmware
(`brhbtfw20.mbn` + `brhbtnv20.bin`) strictly read-only from UFS LUN 4 `bluetooth_a/b`.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

QBT_REPO = "https://github.com/UniXNU/QcaBluetooth.git"
QBT_COMMIT = "a47409377c4f150fa8a92e5c6199a1c9bb376e2b"


def ensure_component(cand: Path | None) -> Path:
    if cand and (cand / "tools/build-userland.py").is_file():
        return cand
    cache = (Path.cwd() / ".cache/qca-bluetooth-baldur/QcaBluetooth").resolve()
    if (cache / "tools/build-userland.py").is_file():
        return cache
    cache.parent.mkdir(parents=True, exist_ok=True)
    if cache.exists():
        shutil.rmtree(cache)
    subprocess.run(["git", "clone", "--quiet", QBT_REPO, str(cache)], check=True)
    subprocess.run(["git", "-C", str(cache), "checkout", "--quiet", QBT_COMMIT], check=True)
    return cache


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("target", choices=("ios27", "macos27"))
    parser.add_argument("--os-root", type=Path, required=True)
    parser.add_argument("--component", type=Path, default=None)
    parser.add_argument("--pagesize", choices=("4096", "16384"),
                        default=os.environ.get("UNIXNU_PAGE_SIZE", "4096"))
    args = parser.parse_args()

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    (out / "report.json").unlink(missing_ok=True)

    component = ensure_component(args.component)
    userland = out / "userland"
    subprocess.run(
        [
            sys.executable, str(component / "tools/build-userland.py"), str(userland),
            "--bluetoothd", str(args.os_root / "usr/sbin/bluetoothd"),
            "--os", args.target, "--pagesize", args.pagesize,
        ],
        check=True,
    )
    report = json.loads((userland / "report.json").read_text())
    names = ("sbin", "lib") if args.target == "macos27" else ("bluetooth-bin", "bluetooth-lib")
    report["directories"] = {names[0]: "userland/bin", names[1]: "userland/lib"}

    marker = dict(
        native_input_sha256=report["native_input_sha256"],
        files={name: item["sha256"] for name, item in report["files"].items()},
    )
    (userland / "bin/QcaBluetooth.runtime").write_text(json.dumps(marker, sort_keys=True) + "\n")
    report["runtime_marker_sha256"] = hashlib.sha256(
        (userland / "bin/QcaBluetooth.runtime").read_bytes()
    ).hexdigest()
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"[baldur-bluetooth-userspace] staged {out} (target={args.target})")


if __name__ == "__main__":
    main()
