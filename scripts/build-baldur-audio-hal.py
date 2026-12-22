#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Baldur CoreAudio AudioServerPlugIn driver bundle (BaldurAudio.driver), signed ad hoc.

  build-baldur-audio-hal.py OUTDIR [TARGET]

For macOS 27.3 (`arm64e-apple-macos27.0`), creates a macOS bundle
(`Contents/Info.plist`, `Contents/MacOS/BaldurAudio`) staged by
`build-boot-runtime.py` into `/Library/Audio/Plug-Ins/HAL/BaldurAudio.driver`.
"""
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
AUDIO_INC = ROOT / "package/BaldurAudio"

if len(sys.argv) not in (2, 3):
    sys.exit(__doc__)

out = Path(sys.argv[1]).resolve()
target = sys.argv[2] if len(sys.argv) == 3 else "arm64e-apple-macos27.0"
macos = "-apple-macos" in target
ios = None if macos else subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
mac = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()

bundle = out / "BaldurAudio.driver"
shutil.rmtree(bundle, ignore_errors=True)
contents = bundle / "Contents" if macos else bundle
(contents / "MacOS" if macos else bundle).mkdir(parents=True)

with tempfile.TemporaryDirectory() as tmp:
    headers = Path(tmp) / "CoreAudio"
    headers.mkdir()
    for name in ("AudioServerPlugIn.h", "AudioHardwareBase.h", "AudioHardware.h"):
        (headers / name).symlink_to(Path(mac) / "System/Library/Frameworks/CoreAudio.framework/Headers" / name)
    executable = contents / "MacOS/BaldurAudio" if macos else bundle / "BaldurAudio"
    subprocess.run(
        [
            "xcrun", "clang", "-target", target,
            "-isysroot", mac if macos else ios,
            "-I", tmp, "-I", str(AUDIO_INC),
            "-O2", "-g0", "-Wall", "-Wextra", "-Werror",
            "-bundle", "-fvisibility=hidden",
            "-framework", "CoreFoundation", "-framework", "IOKit",
            str(ROOT / "hal/ShengAudioPlugIn.c"),
            "-o", str(executable),
        ],
        check=True,
    )

info = plistlib.loads((ROOT / "hal/Info.plist").read_bytes())
info["CFBundleExecutable"] = "BaldurAudio"
info["CFBundleIdentifier"] = "org.unixnu.baldur.audio"
info["CFBundleName"] = "BaldurAudio"
if macos:
    info["CFBundleSupportedPlatforms"] = ["MacOSX"]
    info.pop("MinimumOSVersion", None)
    m = re.search(r"macos([0-9.]+)", target)
    info["LSMinimumSystemVersion"] = m.group(1) if m else "27.0"
(contents / "Info.plist").write_bytes(plistlib.dumps(info))

pagesize = os.environ.get("UNIXNU_PAGE_SIZE", "4096")
if pagesize not in ("4096", "16384"):
    raise SystemExit(f"UNIXNU_PAGE_SIZE must be 4096 or 16384, got {pagesize!r}")
subprocess.run(
    ["codesign", "--force", "--sign", "-", "--pagesize", pagesize,
     "--identifier", "org.unixnu.baldur.audio", str(bundle)],
    check=True,
)
subprocess.run(["codesign", "--verify", "--strict", str(bundle)], check=True)
detail = subprocess.run(
    ["codesign", "--display", "--verbose=4", str(bundle)],
    capture_output=True, text=True, check=True,
).stderr
cdhash = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M).group(1)
(out / "trust.json").write_text(json.dumps({"cdhash": cdhash}, indent=2) + "\n")
(out / "extra-bundles.json").write_text("[]\n")
print(f"{bundle} CDHash {cdhash}")
