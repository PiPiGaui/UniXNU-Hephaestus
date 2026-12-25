#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fetch, prepare, patch (TB323FU WCN7860 Brahma 0xFFF1 + ELF .mbn), and compile
pinned UniXNU/QcaBluetooth for Baldur (TB323FU / SM8850P) macOS 27.3 / iPadOS 27.

On macOS (`UNIXNU_XNU_TARGET=macosx`), compiles `src/qbt_tty.c` exposing `/dev/cu.BLTH`
directly to Apple's macOS `bluetoothd` so Bluetooth keyboards, trackpads, audio, and
peripherals work natively.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from baldur_archive_util import (
    coalesce_weak_for_fixup_chains,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)

QBT_REPO = "https://github.com/UniXNU/QcaBluetooth.git"
QBT_COMMIT = "a47409377c4f150fa8a92e5c6199a1c9bb376e2b"


def ensure_component(cache_dir: Path, tree: Path) -> Path:
    for cand in (
        Path(os.environ["QCA_BLUETOOTH_DIR"]) if os.environ.get("QCA_BLUETOOTH_DIR") else None,
        tree / "drivers/QcaBluetooth",
        cache_dir,
    ):
        if cand and (cand / "include/qbt.h").is_file():
            if (cand / ".git").exists():
                head = subprocess.run(
                    ["git", "-C", str(cand), "rev-parse", "HEAD"],
                    capture_output=True, text=True, check=False,
                ).stdout.strip()
                if head == QBT_COMMIT:
                    subprocess.run(["git", "-C", str(cand), "checkout", "--", "."], check=True)
                    return cand
            else:
                return cand
    cache_dir.parent.mkdir(parents=True, exist_ok=True)
    if cache_dir.exists():
        shutil.rmtree(cache_dir)
    subprocess.run(["git", "clone", "--quiet", QBT_REPO, str(cache_dir)], check=True)
    subprocess.run(["git", "-C", str(cache_dir), "checkout", "--quiet", QBT_COMMIT], check=True)
    return cache_dir


def patch_once(path: Path, old: str, new: str, marker: str, label: str) -> None:
    text = path.read_text()
    if marker in text:
        return
    if old not in text:
        raise AssertionError(f"QcaBluetooth patch {label} anchor missing in {path}")
    path.write_text(text.replace(old, new, 1))


def apply_brahma_patches(component: Path) -> None:
    """Apply TB323FU patch 0030: WCN7860 Brahma 0xFFF1 peripheral baudrate + ELF .mbn drain."""
    # 1. btqca.c: WCN6750 patch-config prelude on QCA_WCN7850 + auto-detect ELF (.mbn) magic + drain before final seg.
    btqca = component / "out/linux/btqca.c"
    patch_once(
        btqca,
        "\tif (soc_type == QCA_WCN6750)\n\t\tqca_send_patch_config_cmd(hdev);\n",
        "\t/* baldur-brahma-prelude: WCN7860 Brahma needs WCN6750 patch-config prelude */\n"
        "\tif (soc_type == QCA_WCN6750 || soc_type == QCA_WCN7850)\n"
        "\t\tqca_send_patch_config_cmd(hdev);\n",
        marker="baldur-brahma-prelude",
        label="btqca-prelude",
    )
    patch_once(
        btqca,
        "\t\tremain -= segsize;\n\t\t/* The last segment is always acked regardless download mode */\n\t\tif (!remain || segsize < MAX_SIZE_PER_TLV_SEGMENT)\n\t\t\tconfig->dnld_mode = QCA_SKIP_EVT_NONE;\n",
        "\t\tremain -= segsize;\n"
        "\t\t/* baldur-brahma-elf-drain: let unacked ELF segments drain before final acked seg */\n"
        "\t\tif (!remain || segsize < MAX_SIZE_PER_TLV_SEGMENT) {\n"
        "\t\t\tif (config->type == ELF_TYPE_PATCH && soc_type == QCA_WCN7850)\n"
        "\t\t\t\tmsleep(config->user_baud_rate == QCA_BAUDRATE_115200 ? 12000 : 1200);\n"
        "\t\t\tconfig->dnld_mode = QCA_SKIP_EVT_NONE;\n"
        "\t\t}\n",
        marker="baldur-brahma-elf-drain",
        label="btqca-elf-drain",
    )
    patch_once(
        btqca,
        "\tret = qca_tlv_check_data(hdev, config, data, size, soc_type);\n",
        "\t/* baldur-brahma-elf-magic: auto-detect ELF .mbn rampatch served from UFS LUN 4 */\n"
        "\tif (config->type == TLV_TYPE_PATCH && size >= 4 &&\n"
        "\t    data[0] == 0x7f && data[1] == 'E' && data[2] == 'L' && data[3] == 'F')\n"
        "\t\tconfig->type = ELF_TYPE_PATCH;\n"
        "\tret = qca_tlv_check_data(hdev, config, data, size, soc_type);\n",
        marker="baldur-brahma-elf-magic",
        label="btqca-elf-magic",
    )

    # 2. qbt_linux.c: Send Brahma 0xFFF1 peripheral subsystem baudrate command before switching host UART speed.
    qbt_linux = component / "src/qbt_linux.c"
    patch_once(
        qbt_linux,
        "static int set_speed(struct qbt *q,uint32_t speed,uint8_t baud) {\n"
        "    int e=q->ops.uart_flow(q->ops.context,false);if(e)return e;\n"
        "    q->speed_reply=false;\n"
        "    e=qbt_send_command(q,0xfc48,&baud,1);\n",
        "static int set_speed(struct qbt *q,uint32_t speed,uint8_t baud) {\n"
        "    /* baldur-brahma-0xfff1: WCN7860 Brahma ROM uses peri-subsystem 0xFFF1 baud cmd */\n"
        "    int e=q->ops.uart_flow(q->ops.context,false);if(e)return e;\n"
        "    q->speed_reply=false;\n"
        "    {\n"
        "        const uint8_t wake_ind = 0xfdu;\n"
        "        (void)q->ops.uart_write(q->ops.context, &wake_ind, 1);\n"
        "        qbt_delay(q, 10);\n"
        "        const uint8_t peri_cmd[7] = { 0x31u, 0x00u, 0xf1u, 0xffu, 0x02u, 0x02u, baud };\n"
        "        size_t off = 0;\n"
        "        while (off < sizeof(peri_cmd)) {\n"
        "            size_t n = q->ops.uart_write(q->ops.context, peri_cmd + off, sizeof(peri_cmd) - off);\n"
        "            if (n) off += n; else qbt_delay(q, 1);\n"
        "        }\n"
        "        qbt_delay(q, 100);\n"
        "    }\n"
        "    e=qbt_send_command(q,0xfc48,&baud,1);\n",
        marker="baldur-brahma-0xfff1",
        label="qbt-linux-brahma-0xfff1",
    )

    # 3. qbt_core.c: Absorb Brahma H4 0x31/0x32 Peri response frames without flagging malformed
    #    or discarding trailing 0xFC48 speed_reply bytes in the same RX DMA buffer.
    qbt_core = component / "src/qbt_core.c"
    patch_once(
        qbt_core,
        "            else if (b >= 2 && b <= 5) {\n"
        "                q->type = b; q->header_length = 0; q->header_need = b == 4 ? 2 : b == 3 ? 3 : 4;\n"
        "                q->drop = !q->service;\n"
        "            } else { q->stats.malformed++; i = length; }\n",
        "            else if (b >= 2 && b <= 5) {\n"
        "                q->type = b; q->header_length = 0; q->header_need = b == 4 ? 2 : b == 3 ? 3 : 4;\n"
        "                q->drop = !q->service;\n"
        "            } else if (b == 0x31 || b == 0x32) {\n"
        "                /* baldur-brahma-peri-evt: absorb WCN7860 Brahma H4 Peri event */\n"
        "                q->type = b; q->header_length = 0; q->header_need = 2; q->drop = true;\n"
        "            } else if (b == 0x00 || b == 0xff) {\n"
        "                /* baldur-brahma-glitch: absorb single idle/wake glitch byte without dropping remainder */\n"
        "                q->stats.malformed++;\n"
        "            } else { q->stats.malformed++; i = length; }\n",
        marker="baldur-brahma-peri-evt",
        label="qbt-core-peri-type",
    )
    patch_once(
        qbt_core,
        "            uint8_t t = q->type;\n"
        "            q->body = t == 4 ? q->header[1] : t == 3 ? q->header[2] :\n"
        "                (q->header[2] | (unsigned)q->header[3] << 8) & (t == 5 ? 0x3fff : 0xffff);\n",
        "            uint8_t t = q->type;\n"
        "            if ((t == 0x31 || t == 0x32) && q->header_length == 2 && q->header[0] == 0x00) {\n"
        "                q->header_need = q->header[1] == 0xf1 ? 2u : 1u; /* baldur-brahma-peri-len */\n"
        "                continue;\n"
        "            }\n"
        "            q->body = (t == 0x31 || t == 0x32) ? q->header[q->header_length - 1] :\n"
        "                t == 4 ? q->header[1] : t == 3 ? q->header[2] :\n"
        "                (q->header[2] | (unsigned)q->header[3] << 8) & (t == 5 ? 0x3fff : 0xffff);\n",
        marker="baldur-brahma-peri-len",
        label="qbt-core-peri-len",
    )


def prepare_macos_tty(component: Path, out: Path) -> Path:
    """Adapt the generated macOS tty without modifying the pinned source."""
    tty = out / "qbt_tty.c"
    source = (component / "src/qbt_tty.c").read_text()
    # At 115200 baud a full Brahma reload can take about 30 seconds.
    timeout = "struct timespec timeout={30,0};"
    if source.count(timeout) != 3:
        raise AssertionError("Unexpected QcaBluetooth tty power/open/boot timeouts")
    source = source.replace(timeout, "struct timespec timeout={45,0};")

    # R159 (BT-B9): Enlarge RX/TX FIFO rings to 64 KiB in BSS (zero binary bloat),
    # guarantee atomic whole-frame H4 enqueue, and reserve 16 KiB for ACL/GATT/SMP/control
    # events so LE advertising floods never drop or corrupt HID/pairing traffic.
    def _sub(src: str, old: str, new: str, label: str) -> str:
        if old not in src:
            raise AssertionError(f"QcaBluetooth tty patch {label} anchor missing")
        return src.replace(old, new, 1)

    source = _sub(
        source,
        "#define BT_TTY_FIFO 8192u",
        "#define BT_TTY_FIFO 65536u\n#define BT_TTY_RX_RESERVE 16384u",
        "fifo-size",
    )
    source = _sub(
        source,
        "    uint8_t rx[BT_TTY_FIFO],tx[BT_TTY_FIFO];",
        "    /* R159: rx/tx moved to zero-init BSS (bt_tty_rx/bt_tty_tx) */",
        "fifo-bss-decl",
    )
    source = _sub(
        source,
        "} bt_tty={.major=-1,.boot=-1,.speed=115200};",
        "} bt_tty={.major=-1,.boot=-1,.speed=115200};\n"
        "static uint8_t bt_tty_rx[BT_TTY_FIFO],bt_tty_tx[BT_TTY_FIFO];",
        "fifo-bss-def",
    )
    source = _sub(
        source,
        "    if(n>BT_TTY_FIFO-bt_tty.rx_len) n=BT_TTY_FIFO-bt_tty.rx_len;\n"
        "    if(n) {\n"
        "        bt_tty_fifo_put(bt_tty.rx,bt_tty.rx_head,&bt_tty.rx_len,data,n);\n"
        "        bt_tty_wake_readers();\n"
        "    }",
        "    const bool is_le_adv=(n>=4u && data[0]==0x04u && data[1]==0x3eu && "
        "(data[3]==0x02u || data[3]==0x0du));\n"
        "    const uint32_t free_bytes=BT_TTY_FIFO-bt_tty.rx_len;\n"
        "    if(is_le_adv && free_bytes<BT_TTY_RX_RESERVE+n) {\n"
        "        bt_tty.rx_dropped+=n;lck_mtx_unlock(&bt_tty_lock);return n;\n"
        "    }\n"
        "    if(n>free_bytes) {\n"
        "        lck_mtx_unlock(&bt_tty_lock);return 0;\n"
        "    }\n"
        "    bt_tty_fifo_put(bt_tty_rx,bt_tty.rx_head,&bt_tty.rx_len,data,n);\n"
        "    bt_tty_wake_readers();",
        "rx-atomic-reserve",
    )
    source = _sub(
        source,
        "bt_tty_fifo_get(bt_tty.tx,&bt_tty.tx_head,&bt_tty.tx_len,data,n);",
        "bt_tty_fifo_get(bt_tty_tx,&bt_tty.tx_head,&bt_tty.tx_len,data,n);",
        "tx-take-bss",
    )
    source = _sub(
        source,
        "bt_tty_fifo_get(bt_tty.rx,&bt_tty.rx_head,&bt_tty.rx_len,chunk,n);",
        "bt_tty_fifo_get(bt_tty_rx,&bt_tty.rx_head,&bt_tty.rx_len,chunk,n);",
        "rx-read-bss",
    )
    source = _sub(
        source,
        "bt_tty_fifo_put(bt_tty.tx,bt_tty.tx_head,&bt_tty.tx_len,chunk,n);",
        "bt_tty_fifo_put(bt_tty_tx,bt_tty.tx_head,&bt_tty.tx_len,chunk,n);",
        "tx-write-bss",
    )
    # A daemon restart can queue another power-on during the old session's
    # BT_EN-low delay. Only completion of that request can release its waiter.
    tty.write_text(source + r"""
void baldur_qbt_runtime_fault(int error)
{
    lck_mtx_lock(&bt_tty_lock);
    bt_tty.boot=error ? error : EIO;
    bt_tty.rx_head=bt_tty.rx_len=bt_tty.tx_head=bt_tty.tx_len=0;
    printf("[bluetooth tty] power=0 error=%d pending_on=%u\n",
           bt_tty.boot,bt_tty.power_pending ? 1u : 0u);
    wakeup(&bt_tty.boot);
    bt_tty_wake_readers();
    bt_tty_wake_writers();
    lck_mtx_unlock(&bt_tty_lock);
    bt_kick();
}
""")
    patch_once(
        out / "include/qbt_transport.h",
        "void qbt_transport_power_result(",
        "#define BALDUR_QBT_RUNTIME_FAULT 1\n"
        "void baldur_qbt_runtime_fault(int error);\n"
        "void qbt_transport_power_result(",
        marker="BALDUR_QBT_RUNTIME_FAULT",
        label="baldur-tty-runtime-fault",
    )
    return tty


def build_compile_cmd(record: dict, src: Path, obj: Path, includes: list[Path]) -> list[str]:
    base_args = list(record["arguments"])
    orig_file = str(record["file"])
    cmd: list[str] = []
    i = 0
    while i < len(base_args):
        v = base_args[i]
        if v == orig_file:
            cmd.append(str(src))
        elif v == "-o":
            cmd += ["-o", str(obj)]
            i += 1
        elif v in ("-MF", "-MT", "-MQ", "-MJ"):
            i += 1
        elif v == "-Xclang" and i + 1 < len(base_args) and base_args[i + 1].startswith("-W"):
            i += 1
        elif v.startswith("-O") and len(v) <= 5:
            pass
        elif v.startswith("--target="):
            cmd.append(v)
        elif not v.startswith("-W"):
            cmd.append(v)
        i += 1
    for d in includes:
        cmd += ["-I", str(d)]
    cmd += [
        "-Oz", "-mno-outline", "-mgeneral-regs-only",
        "-Wall", "-Wextra",
        "-Wno-unknown-warning-option", "-Wno-unused-parameter",
        "-Wno-sign-compare", "-Wno-unused-but-set-variable",
        "-Wno-unused-but-set-global", "-Wno-missing-field-initializers",
        "-Wno-missing-designated-field-initializers", "-Wno-deprecated-volatile",
        "-Wno-unused-function",
    ]
    return cmd


def main() -> None:
    device, tree, framework, _ = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    out = tree / "build/baldur-qca-bluetooth"
    out.mkdir(parents=True, exist_ok=True)
    cache_dir = tree / ".cache/qca-bluetooth-baldur/QcaBluetooth"
    component = ensure_component(cache_dir, tree)

    subprocess.run([sys.executable, str(component / "tools/prepare-linux.py")], check=True)
    apply_brahma_patches(component)

    inc_out = out / "include"
    inc_out.mkdir(parents=True, exist_ok=True)
    for hdr in ("qbt.h", "qbt_geni.h", "qbt_transport.h"):
        shutil.copy2(component / "include" / hdr, inc_out / hdr)

    # Default to macOS /dev/cu.BLTH when building macOS 27.3 (UNIXNU_XNU_TARGET=macosx).
    front = (prepare_macos_tty(component, out) if os.environ.get("UNIXNU_XNU_TARGET", "macosx") == "macosx"
             else component / "src/qbt_transport.c")
    sources = [
        component / "src/qbt_core.c",
        component / "src/qbt_linux.c",
        component / "src/qbt_geni.c",
        front,
        component / "out/linux/btqca.c",
    ]
    record = load_compile_record(tree, "bsd/DEVELOPMENT/kern_exec.o.json")
    includes = [inc_out, component / "include", component / "src", component / "shim", component / "out/linux"]

    objects: list[Path] = []
    for src in sources:
        obj = out / f"{src.stem}.o"
        cmd = build_compile_cmd(record, src, obj, includes)
        res = subprocess.run(cmd, cwd=record["directory"], capture_output=True, text=True)
        (out / f"{src.stem}.log").write_text(res.stdout + res.stderr)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            raise SystemExit(f"QcaBluetooth compile failed: {src}")
        target.check_object(obj.read_bytes(), src.name)
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, out, objects)
    archive = out / "libBaldurQcaBluetooth.a"
    pack_archive_and_invalidate(tree, archive, objects)
    print(f"Built {archive} ({len(objects)} objects, front={front})")


if __name__ == "__main__":
    main()
