#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage signed Baldur Wi-Fi userspace daemon (unixnu-wpa_supplicant 2.12),
wpa_supplicant.conf, and macOS LaunchDaemon plist for the Data addon.

Zero proprietary firmware blobs are staged: Baldur loads all WCN7860 Peach v2
firmware strictly read-only from UFS LUN 4 `modem_a/b` at runtime (`firmware_prefix = ""`).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ATH12K_REPO = "https://github.com/UniXNU/Ath12kWifi.git"
ATH12K_COMMIT = "61c3fac122ccfdc54c4adc70eae93c545918928c"


def ensure_component(component: Path) -> None:
    if (component / "tools/build-supplicant.py").is_file() and (component / "deps/wpa_supplicant-2.12").is_dir():
        return
    if not (component / "tools/build-supplicant.py").is_file():
        component.parent.mkdir(parents=True, exist_ok=True)
        if component.exists():
            shutil.rmtree(component)
        subprocess.run(["git", "clone", "--quiet", ATH12K_REPO, str(component)], check=True)
        subprocess.run(["git", "-C", str(component), "checkout", "--quiet", ATH12K_COMMIT], check=True)
    fs = component / "tools/fetch-sources.py"
    txt = fs.read_text()
    old_clone = (
        '        subprocess.run(["git", "clone", "--depth", "1", "--branch", source["ref"],\n'
        '                        "--filter=blob:none", "--sparse", source["url"], str(directory)], check=True)\n'
    )
    new_clone = (
        '        clone_url = ("https://github.com/gregkh/linux.git"\n'
        '                     if source["url"] == "https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git"\n'
        '                     else source["url"])\n'
        '        subprocess.run(["git", "clone", "--depth", "1", "--branch", source["ref"],\n'
        '                        "--filter=blob:none", "--sparse", clone_url, str(directory)], check=True)\n'
    )
    if "github.com/gregkh/linux.git" not in txt and old_clone in txt:
        txt = txt.replace(old_clone, new_clone, 1)
    old = (
        '    revision = git(directory, "rev-parse", "HEAD")\n'
        '    if revision != source["commit"]:\n'
        '        raise SystemExit(f"{name}: expected {source[\'commit\']}, found {revision}; preserve the existing checkout and select the locked source")\n'
    )
    if 'fetch", "--depth", "1", "origin", source["commit"]' not in txt and old in txt:
        new = (
            '    revision = git(directory, "rev-parse", "HEAD")\n'
            '    if revision != source["commit"] and not check_only:\n'
            '        subprocess.run(["git", "-C", str(directory), "fetch", "--depth", "1", "origin", source["commit"]], check=True)\n'
            '        subprocess.run(["git", "-C", str(directory), "checkout", "--quiet", source["commit"]], check=True)\n'
            '        revision = git(directory, "rev-parse", "HEAD")\n'
            '    if revision != source["commit"]:\n'
            '        raise SystemExit(f"{name}: expected {source[\'commit\']}, found {revision}; preserve the existing checkout and select the locked source")\n'
        )
        txt = txt.replace(old, new, 1)
    fs.write_text(txt)
    subprocess.run(["bash", str(component / "tools/fetch-sources.sh")], check=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("target", choices=("ios27", "macos27"))
    parser.add_argument("--component", type=Path, default=None)
    args = parser.parse_args()

    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    (out / "report.json").unlink(missing_ok=True)
    macos = args.target == "macos27"
    pagesize = os.environ.get("UNIXNU_PAGE_SIZE", "4096")

    for sub in ("bin", "etc/wifi", "daemons"):
        (out / sub).mkdir(parents=True, exist_ok=True)

    (out / "etc/wifi/wpa_supplicant.conf").write_text(
        "# Baldur TB323FU WCN7860: networks arrive over org.unixnu.wifi.control.\n"
        "ap_scan=1\n"
    )
    job = {
        "Label": "org.unixnu.wifi.supplicant",
        "ProgramArguments": [
            "/private/var/ngpu/bin/unixnu-wpa_supplicant" if macos else "/usr/libexec/unixnu-wpa_supplicant",
            "-Dsheng",
            "-ien0",
            "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf",
            "-q",
            "-s",
        ],
        "RunAtLoad": True,
        "KeepAlive": True,
        "ThrottleInterval": 3,
        "UserName": "root",
        "Umask": 0o77,
        "ProcessType": "Interactive",
    }
    (out / "daemons/org.unixnu.wifi.supplicant.plist").write_bytes(plistlib.dumps(job))

    component = (args.component or (Path.cwd() / ".cache/ath12k-baldur/Ath12kWifi")).resolve()
    ensure_component(component)
    supplicant_target = "macos" if macos else "ios"
    subprocess.run(
        [sys.executable, str(component / "tools/build-supplicant.py"), "--target", supplicant_target],
        check=True,
    )
    binary = out / "bin/unixnu-wpa_supplicant"
    shutil.copy2(component / f"out/wpa-{supplicant_target}/bin/wpa_supplicant", binary)
    binary.chmod(0o755)

    entitlements = out / "entitlements.plist"
    entitlements.write_bytes(plistlib.dumps({} if macos else {"com.apple.private.security.no-container": True}))
    subprocess.run(
        [
            "codesign", "--force", "--sign", "-", "--pagesize", pagesize,
            "--identifier", "org.unixnu.wifi.supplicant",
            "--entitlements", str(entitlements), str(binary),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(binary)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(binary)],
        check=True, capture_output=True, text=True,
    ).stderr
    match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not match:
        raise SystemExit("signed unixnu-wpa_supplicant has no CDHash")

    files = [
        p for sub in ("bin", "etc/wifi", "daemons")
        for p in sorted((out / sub).rglob("*")) if p.is_file()
    ]
    report = {
        "built": True,
        "target": args.target,
        "cdhash": match.group(1),
        "firmware_prefix": "",
        "daemons_prefix": "Library/LaunchDaemons" if macos else "daemons",
        "files": {str(p.relative_to(out)): hashlib.sha256(p.read_bytes()).hexdigest() for p in files},
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"[baldur-wifi-userspace] staged {out} (target={args.target})")


if __name__ == "__main__":
    main()
