#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""One Baldur development cycle. Install over SSH and optionally return through USB Fastboot."""
import argparse
import base64
import getpass
import hashlib
import logging
import os
from pathlib import Path
import re
import secrets
import shlex
import subprocess
import time

import paramiko

SIZE = 96 << 20


def digest(data):
    return hashlib.sha256(data).hexdigest()


class PinnedHost(paramiko.MissingHostKeyPolicy):
    def __init__(self, fingerprint):
        self.fingerprint = fingerprint

    def missing_host_key(self, client, hostname, key):
        actual = "SHA256:" + base64.b64encode(hashlib.sha256(key.asbytes()).digest()).decode().rstrip("=")
        if self.fingerprint != actual:
            raise ValueError("Tablet SSH host key changed")


def connect(args):
    client = paramiko.SSHClient()
    client.set_missing_host_key_policy(PinnedHost(args.fingerprint))
    try:
        client.connect(args.host, username=args.user, password=args.password, timeout=6,
                       banner_timeout=7, auth_timeout=8, allow_agent=False, look_for_keys=False)
        return client
    except Exception:
        client.close()
        raise


def remote(client, cmd, password=None, data=None, restart=False):
    if password is not None:
        cmd = "sudo -k -S -p '' -- /bin/sh -c " + shlex.quote(cmd)
    x, y, z = client.exec_command(cmd, timeout=180)
    if password is not None:
        x.write(password + "\n")
    if data is not None:
        x.write(data)
    x.flush()
    x.channel.shutdown_write()
    if restart:
        # The kernel can disconnect Wi-Fi before the shell returns an exit status.
        x.channel.settimeout(5)
        try:
            output = y.read()
        except TimeoutError:
            return b""
    else:
        output = y.read()
    rc = y.channel.recv_exit_status()
    if rc and not (restart and rc == -1):
        raise RuntimeError(f"remote exit {rc}: " + (output[-320:] + z.read()[-320:]).decode(errors="replace"))
    return output


def fastboot_return(binary):
    def fb(*argv):
        return subprocess.run([binary, *argv], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              check=True, timeout=35, text=True).stdout

    until = time.monotonic() + 120
    while time.monotonic() < until:
        serials = re.findall(r"^(\S+)\s+fastboot\s*$", fb("devices"), re.M)
        if serials:
            break
        time.sleep(2)
    if len(serials) != 1:
        raise RuntimeError("Expected one USB Fastboot device")
    expected = {"product": "Baldur", "is-userspace": "no", "unlocked": "yes", "current-slot": "b",
                "slot-successful:b": "yes", "slot-unbootable:b": "no", "partition-size:boot_b": "0x6000000"}
    for var, value in expected.items():
        answer = fb("-s", serials[0], "getvar", var)
        if not re.search(rf"^{re.escape(var)}:\s*{value}\s*$", answer, re.M | re.I):
            raise RuntimeError("Unexpected Fastboot response for " + var)
    print("USB Fastboot confirmed Baldur, slot B, 96 MiB", flush=True)
    print(fb("-s", serials[0], "continue").strip(), flush=True)


TRIAL = "/private/var/db/baldur-native-once"


def request_native(run):
    # Same filesystem and one rename. No changes to either bundle or to the
    # normal boot selection. The kernel synchronously consumes the marker.
    run(f"set -e; umask 077; p=$(mktemp {TRIAL}.XXXXXXXX); "
        f"printf 'native1\\n' > \"$p\"; mv -f \"$p\" {TRIAL}; sync")


def native_clients(client, password):
    path = "/Library/GPUBundles/BaldurNativeMetal.bundle/Contents/MacOS/BaldurNativeMetal"
    status = remote(client, f'test "$(cat {TRIAL})" = native0 && '
                    "ioreg -r -c AGXAccelerator -l -d 1 | grep -F '\"BaldurNativeTrial\" = Yes' && "
                    "for proc in WindowServer baldur-rotate; do "
                    "pid=$(pgrep -x \"$proc\" | head -1); test -n \"$pid\" || exit 1; "
                    "echo \"$proc $pid\"; /usr/sbin/lsof -nP -p \"$pid\" 2>/dev/null | "
                    "awk '/GPUBundles\\/.*\\/Contents\\/MacOS\\/|libvulkan_freedreno/ {print $NF}'; "
                    "done", password)
    pieces = re.split(rb"^(?:WindowServer|baldur-rotate) [0-9]+\r?$", status, flags=re.M)
    if len(pieces) != 3 or any(path.encode() not in part.splitlines() or
          b"/NativeAdrenoMetal.bundle/" in part or b"libvulkan_freedreno" in part for part in pieces[1:]):
        raise RuntimeError("NativeMetal is not the sole driver in both display clients")
    print(status.decode().strip(), flush=True)


def return_to_desktop(args, old_session):
    until = time.monotonic() + 210
    while time.monotonic() < until:
        time.sleep(4)
        try:
            with connect(args) as c:
                session = remote(c, "sysctl -n kern.bootsessionuuid").strip()
                if not session or session == old_session:
                    continue
                status = remote(c, "pgrep -x WindowServer && ioreg -r -c ArmCpu -d 1 -l | "
                                "grep -m1 'BaldurBootResetReady' && tail -1 /var/log/baldur-rotate.log")
                if b'BaldurBootResetReady" = 1' in status and b"failed=0 " in status:
                    if args.native_once:
                        native_clients(c, args.password)
                    print("New macOS session, WindowServer and GPU rotation online")
                    print(status.decode().strip())
                    return
        except (OSError, EOFError, RuntimeError, paramiko.SSHException):
            pass
    if args.native_once:
        # Only roll back a consumed trial on a *different* boot with no usable
        # desktop. Missing lsof evidence alone is not a reason to restart.
        with connect(args) as c:
            session = remote(c, "sysctl -n kern.bootsessionuuid").strip()
            if session and session != old_session:
                check = remote(c, f'test "$(cat {TRIAL})" = native0 && '
                               "ioreg -r -c AGXAccelerator -l -d 1 | grep BaldurNativeTrial && "
                               "if ! pgrep -x WindowServer || ! pgrep -x baldur-rotate; then echo offline; fi",
                               args.password)
                if b"offline" in check:
                    print("Native display clients missing, returning to normal boot", flush=True)
                    remote(c, "/sbin/shutdown -r now", args.password, restart=True)
                    args.native_once = False
                    return_to_desktop(args, session)
                    raise RuntimeError("Native trial failed, normal desktop restored")
    raise RuntimeError("No healthy macOS session confirmed after restart")


def cycle(args):
    tool = args.tool.read_bytes()
    image = args.image.read_bytes() if args.image else None
    if image is not None:
        if len(image) != SIZE or digest(image) != args.sha256.lower():
            raise ValueError("Expected the exact pre-verified 96 MiB image")
    work = "/private/tmp/baldur-update-" + secrets.token_hex(6)
    with connect(args) as c:
        old = remote(c, "sysctl -n kern.bootsessionuuid").strip()
        if not old:
            raise RuntimeError("Cannot identify the current boot")
        remote(c, f"umask 077 && mkdir {work}")

        def put(name, data):
            value = remote(c, f"cd {work} && cat > {name} && chmod 700 {name} && shasum -a 256 {name}", data=data)
            if not value.startswith(digest(data).encode()):
                raise RuntimeError("Upload verification failed for " + name)

        def run(cmd, **kw):
            return remote(c, f"cd {work} && {cmd}", args.password, **kw)

        put("update", tool)
        print(run("codesign --verify --strict update && ./update status").decode().strip(), flush=True)
        if image is not None:
            # Save the current image off-device before allowing the first write.
            print(run("./update backup before.img").decode().strip(), flush=True)
            before = run("cat before.img")
            if len(before) != SIZE or not before.startswith(b"ANDROID!"):
                raise RuntimeError("Invalid boot_b backup")
            args.backups.mkdir(parents=True, exist_ok=True)
            target = args.backups / (digest(before) + ".img")
            if not target.exists():
                with target.open("xb") as f:
                    f.write(before)
                    f.flush()
                    os.fsync(f.fileno())
            if target.read_bytes() != before:
                raise RuntimeError("Host backup mismatch")
            print("Backup verified on host", target, flush=True)
            if before == image:
                print("Already installed, skipping all writes")
            else:
                put("candidate.img", image)
                result = run(f"caffeinate -is ./update install candidate.img captured.img {digest(image)}")
                print(result.decode().strip(), flush=True)
                if (b"Install and independent readback verified." not in result or
                        ("original sha256=" + digest(before)).encode() not in result or
                        ("readback sha256=" + digest(image)).encode() not in result):
                    raise RuntimeError("Unconfirmed image, leaving the tablet running")
        if args.restart == "none":
            return
        if args.native_once:
            request_native(run)
        print("Requesting", args.restart, flush=True)
        run("./update bootloader" if args.restart == "fastboot" else "/sbin/shutdown -r now", restart=True)
    if args.restart == "fastboot":
        fastboot_return(args.fastboot)
    return_to_desktop(args, old)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--host", required=True)
    p.add_argument("--user", required=True)
    p.add_argument("--fingerprint", required=True, help="trusted SSH SHA256:... fingerprint")
    p.add_argument("--tool", type=Path, required=True, help="signed macOS baldur-update executable")
    p.add_argument("--image", type=Path, help="AVB-verified boot_b image")
    p.add_argument("--sha256", help="expected digest from the signed build")
    p.add_argument("--backups", type=Path)
    p.add_argument("--restart", choices=("none", "reboot", "fastboot"), default="none")
    p.add_argument("--fastboot", default="fastboot")
    p.add_argument("--native-once", action="store_true",
                   help="R58+ only: try NativeMetal for the next boot and verify both display clients")
    args = p.parse_args()
    if args.native_once and args.restart == "none":
        p.error("--native-once requires --restart reboot or fastboot")
    if args.image and not (args.backups and args.sha256):
        p.error("--image requires --sha256 and --backups")
    logging.getLogger("paramiko.transport").setLevel(logging.CRITICAL)
    args.password = os.environ.get("BALDUR_SSH_PASSWORD") or getpass.getpass("Tablet login and sudo password: ")
    cycle(args)


if __name__ == "__main__":
    main()
