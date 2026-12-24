#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR Touch/Pen/Buttons/Lid & macOS 27.3 IOHIDDevice archive (libBaldurTouch.a)."""
from __future__ import annotations

import json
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

    output = tree / "build/baldur-touch"
    output.mkdir(parents=True, exist_ok=True)

    # Generate BaldurHidSlots.h from reviewed 26C5035r IOHIDDevice ABI fixture.
    hid_abi = json.loads((device / "scripts/hid-device-26C5035r.json").read_text())
    hid_slots = hid_abi["slots"]
    hid_bindings = hid_abi["bindings"]
    hid_divs = ", ".join(f"{int(d, 16):#06x}" for _, d in hid_slots)
    (output / "BaldurHidSlots.h").write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        f'#define BALDUR_HID_METACLASS_VA {int(hid_bindings["__ZN11IOHIDDevice10gMetaClassE"], 16):#x}ULL\n'
        f'#define BALDUR_HID_VTABLE_VA {int(hid_abi["vtable"], 16):#x}ULL\n'
        f'#define BALDUR_HID_C2_VA {int(hid_bindings["__ZN11IOHIDDeviceC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define BALDUR_HID_INSTANCE_SIZE {int(hid_abi["instance_size"], 16):#x}U\n'
        f"#define BALDUR_HID_SLOT_COUNT {len(hid_slots)}U\n"
        f"static const uint16_t baldur_hid_slot_diversity[{len(hid_slots)}] = {{ {hid_divs} }};\n"
    )

    src_dir = device / "package/BaldurTouch"
    pkg_dir = device / "package"
    ipc_dir = device / "package/BaldurPlatformIpc"
    geni_spi_dir = framework / "drivers/QcomGeniSpi"
    includes = [output, src_dir, pkg_dir, ipc_dir, geni_spi_dir,
                tree / ".cache/xnu-work/osfmk", tree / ".cache/xnu-work/libkern"]

    sources = [
        (geni_spi_dir / "GeniSpi.c", True, ["-Oz"]),
        (src_dir / "BaldurNt36536.c", True, ["-Oz"]),
        (src_dir / "BaldurHidInput.cpp", False, ["-Oz"]),
        (src_dir / "BaldurTouch.cpp", False, ["-Oz"]),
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
    archive = output / "libBaldurTouch.a"
    pack_archive_and_invalidate(tree, archive, objects)
    print(f"Built {archive} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
