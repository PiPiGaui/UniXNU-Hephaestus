#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR SM8850P CAMSS (Rear S5KJNS + Front GC08A8) & Pure-Kernel Virtual UVC 1.1 archive (libBaldurCamera.a)."""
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


def emit_uvc_slots_header(device: Path, out_hdr: Path) -> None:
    uvc = json.loads((device / "scripts/usb-uvc-26C5035r.json").read_text())
    hc = uvc["controller"]
    pt = uvc["port"]
    helpers = uvc["helpers"]

    def fmt_divs(slots: list) -> str:
        return ", ".join(f"{int(d, 16):#06x}" for _, d in slots)

    out_hdr.write_text(
        "#pragma once\n"
        "#include <stdint.h>\n"
        f'#define BALDUR_UVC_HC_METACLASS_VA {int(hc["bindings"]["__ZN22AppleUSBHostController10gMetaClassE"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HC_VTABLE_VA {int(hc["vtable"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HC_C2_VA {int(hc["bindings"]["__ZN22AppleUSBHostControllerC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HC_INSTANCE_SIZE {int(hc["instance_size"], 16):#x}U\n'
        f'#define BALDUR_UVC_HC_SLOT_COUNT {len(hc["slots"])}U\n'
        f'static const uint16_t baldur_uvc_hc_slot_diversity[{len(hc["slots"])}] = {{ {fmt_divs(hc["slots"])} }};\n\n'
        f'#define BALDUR_UVC_PORT_METACLASS_VA {int(pt["bindings"]["__ZN16AppleUSBHostPort10gMetaClassE"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_PORT_VTABLE_VA {int(pt["vtable"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_PORT_C2_VA {int(pt["bindings"]["__ZN16AppleUSBHostPortC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_PORT_INSTANCE_SIZE {int(pt["instance_size"], 16):#x}U\n'
        f'#define BALDUR_UVC_PORT_SLOT_COUNT {len(pt["slots"])}U\n'
        f'static const uint16_t baldur_uvc_port_slot_diversity[{len(pt["slots"])}] = {{ {fmt_divs(pt["slots"])} }};\n\n'
        f'#define BALDUR_UVC_HELP_REQ_GET_PIPE  {int(helpers["__ZNK17AppleUSBIORequest7getPipeEv"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_REQ_GET_DEV   {int(helpers["__ZNK17AppleUSBIORequest9getDeviceEv"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_REQ_COMPLETE  {int(helpers["__ZN17AppleUSBIORequest8completeEv"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_REQ_GET_BUF   {int(helpers["__ZNK17AppleUSBIORequest9getBufferEv"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_REQ_GET_LEN   {int(helpers["__ZNK17AppleUSBIORequest11getIOLengthEv"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_REQ_GET_SETUP {int(helpers["__ZNK17AppleUSBIORequest10getRequestEv"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_REQ_SET_STAT  {int(helpers["__ZN17AppleUSBIORequest9setStatusEi"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_REQ_SET_XFER  {int(helpers["__ZN17AppleUSBIORequest19setBytesTransferredEj"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_REQ_SET_TS    {int(helpers["__ZN17AppleUSBIORequest12setTimeStampEy"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_DEV_GET_ADDR  {int(helpers["__ZNK15IOUSBHostDevice10getAddressEv"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_PIPE_CREATE   {int(helpers["__ZN13IOUSBHostPipe24withDescriptorsAndOwnersEPKN11StandardUSB18EndpointDescriptorEPKNS0_23ConfigurationDescriptorEP22AppleUSBHostControllerP15IOUSBHostDeviceP18IOUSBHostInterfaceht"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_PIPE_GET_EP   {int(helpers["__ZN13IOUSBHostPipe21getEndpointDescriptorENS_29tGetEndpointDescriptorOptionsE"], 16):#x}ULL\n'
        f'#define BALDUR_UVC_HELP_PORT_RESET    {int(helpers["__ZN16AppleUSBHostPort5resetEjNS_37AppleUSBHostPortTerminateDeviceReasonE"], 16):#x}ULL\n'
    )


def main() -> None:
    device, tree, framework, _ = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_rec = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_rec = load_compile_record(tree, "osfmk/DEVELOPMENT/startup.o.json")

    output = tree / "build/baldur-camera"
    output.mkdir(parents=True, exist_ok=True)
    emit_uvc_slots_header(device, output / "BaldurUvcSlots.h")

    src_dir = device / "package/BaldurCamera"
    pkg_dir = device / "package"
    ipc_dir = device / "package/BaldurPlatformIpc"
    xnu_work = tree / ".cache/xnu-work"
    includes = [output, src_dir, pkg_dir, ipc_dir, xnu_work / "osfmk", xnu_work / "libkern"]

    sources = [
        (src_dir / "BaldurCamClock.c", True, ["-Oz"]),
        (src_dir / "QcomCamCci.c", True, ["-Oz"]),
        (src_dir / "QcomCamIsp.c", True, ["-Oz"]),
        (src_dir / "BaldurCamss.cpp", False, ["-Oz"]),
        (src_dir / "BaldurVirtualUvc.cpp", False, ["-Oz"]),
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
    archive = output / "libBaldurCamera.a"
    pack_archive_and_invalidate(tree, archive, objects)
    print(f"Built {archive} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
