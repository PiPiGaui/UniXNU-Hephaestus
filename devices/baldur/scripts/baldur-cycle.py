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
                    print("New macOS session, WindowServer and GPU rotation online")
                    print(status.decode().strip())
                    return
        except (OSError, EOFError, RuntimeError, paramiko.SSHException):
            pass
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
    args = p.parse_args()
    if args.image and not (args.backups and args.sha256):
        p.error("--image requires --sha256 and --backups")
    logging.getLogger("paramiko.transport").setLevel(logging.CRITICAL)
    args.password = os.environ.get("BALDUR_SSH_PASSWORD") or getpass.getpass("Tablet login and sudo password: ")
    cycle(args)


if __name__ == "__main__":
    main()
