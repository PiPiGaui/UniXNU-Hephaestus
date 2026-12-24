#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR Dual Type-C USB 3.2/2.0 & DisplayPort 1.4 External Display archive (libBaldurUsbDp.a)."""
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


def emit_slots_header(device: Path, out_hdr: Path) -> None:
    xdci = json.loads((device / "scripts/usb-xdci-26C5035r.json").read_text())
    xhci = json.loads((device / "scripts/usb-xhci-26C5035r.json").read_text())
    extfb = json.loads((device / "scripts/legacy-display-26C5035r.json").read_text())

    def fmt_divs(slots: list) -> str:
        return ", ".join(f"{int(d, 16):#06x}" for _, d in slots)

    out_hdr.write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        f'#define BALDUR_XDCI_METACLASS_VA {int(xdci["bindings"]["__ZN12AppleUSBXDCI10gMetaClassE"], 16):#x}ULL\n'
        f'#define BALDUR_XDCI_VTABLE_VA {int(xdci["vtable"], 16):#x}ULL\n'
        f'#define BALDUR_XDCI_C2_VA {int(xdci["bindings"]["__ZN12AppleUSBXDCIC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define BALDUR_XDCI_INSTANCE_SIZE {int(xdci["instance_size"], 16):#x}U\n'
        f'#define BALDUR_XDCI_SLOT_COUNT {len(xdci["slots"])}U\n'
        f'static const uint16_t baldur_xdci_slot_diversity[{len(xdci["slots"])}] = {{ {fmt_divs(xdci["slots"])} }};\n\n'
        f'#define BALDUR_XHCI_METACLASS_VA {int(xhci["bindings"]["__ZN12AppleUSBXHCI10gMetaClassE"], 16):#x}ULL\n'
        f'#define BALDUR_XHCI_VTABLE_VA {int(xhci["vtable"], 16):#x}ULL\n'
        f'#define BALDUR_XHCI_C2_VA {int(xhci["bindings"]["__ZN12AppleUSBXHCIC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define BALDUR_XHCI_INSTANCE_SIZE {int(xhci["instance_size"], 16):#x}U\n'
        f'#define BALDUR_XHCI_SLOT_COUNT {len(xhci["slots"])}U\n'
        f'static const uint16_t baldur_xhci_slot_diversity[{len(xhci["slots"])}] = {{ {fmt_divs(xhci["slots"])} }};\n\n'
        f'#define BALDUR_EXTFB_METACLASS_VA {int(extfb["bindings"]["__ZN25IOMobileFramebufferLegacy10gMetaClassE"], 16):#x}ULL\n'
        f'#define BALDUR_EXTFB_VTABLE_VA {int(extfb["vtable"], 16):#x}ULL\n'
        f'#define BALDUR_EXTFB_C2_VA {int(extfb["bindings"]["__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define BALDUR_EXTFB_INSTANCE_SIZE {int(extfb["instance_size"], 16):#x}U\n'
        f'#define BALDUR_EXTFB_SLOT_COUNT {len(extfb["slots"])}U\n'
        f'static const uint16_t baldur_extfb_slot_diversity[{len(extfb["slots"])}] = {{ {fmt_divs(extfb["slots"])} }};\n'
    )


def main() -> None:
    device, tree, framework, _ = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_rec = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")

    output = tree / "build/baldur-usb-dp"
    output.mkdir(parents=True, exist_ok=True)
    emit_slots_header(device, output / "BaldurUsbSlots.h")

    src_dir = device / "package/BaldurUsbDp"
    pkg_dir = device / "package"
    ipc_dir = device / "package/BaldurPlatformIpc"
    dpu_dir = device / "package/BaldurDpuDisplay"
    aud_dir = device / "package/BaldurAudio"
    xnu_work = tree / ".cache/xnu-work"
    includes = [
        output, src_dir, pkg_dir, ipc_dir, dpu_dir, aud_dir,
        xnu_work / "osfmk", xnu_work / "libkern",
    ]

    sources = [
        src_dir / "BaldurUsb.cpp",
        src_dir / "BaldurBattery.cpp",
        src_dir / "BaldurDp.cpp",
        src_dir / "BaldurExternalDisplay.cpp",
    ]

    objects: list[Path] = []
    for path in sources:
        obj = output / f"{path.stem}.o"
        cmd = build_compile_cmd(cxx_rec, path, obj, includes, ["-Oz"], c_only=False)
        res = subprocess.run(cmd, cwd=cxx_rec["directory"], text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), path.name)
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects)
    archive = output / "libBaldurUsbDp.a"
    pack_archive_and_invalidate(tree, archive, objects)
    print(f"Built {archive} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
