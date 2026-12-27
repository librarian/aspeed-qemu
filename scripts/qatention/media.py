#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read a fresh ISO through QATENtion, X10 firmware and a Linux USB guest."""

import argparse
from contextlib import ExitStack
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from initrd import initramfs
from live import guest_ready, running, wait_until
from x10 import launch, MEDIA_PORT


MEDIA_INIT = """
echo GUEST_READY
# Some kernels also enumerate QEMU's empty IDE DVD drive as sr0.
disc=
while [ -z "$disc" ]; do
    for drive in /sys/class/block/sr*; do
        [ -r "$drive/device/vendor" ] || continue
        read -r vendor < "$drive/device/vendor"
        read -r model < "$drive/device/model"
        [ "$vendor" = IPMI ] && [ "$model" = "Virtual CDROM" ] || continue
        dev="/dev/${drive##*/}"
        if mount -t iso9660 -o ro "$dev" /media 2>/dev/null; then
            disc=$dev
            break
        fi
    done
    [ -n "$disc" ] || sleep 1
done
sha256sum /media/verify.bin
umount /media
echo READ_DONE
while [ -b "$disc" ]; do sleep 1; done
echo CD_REMOVED
while true; do sleep 10; done
"""


def verify(args, work, payload):
    source = work / "frame.rgb"
    source.write_bytes(bytes(640 * 480 * 3))
    hid, cdrom = work / "hid.sock", work / "cdrom.sock"
    host_log = work / "host.log"
    with ExitStack() as stack:
        bmc = stack.enter_context(running(
            launch(args.binaries, args.image, source, work, hid, cdrom)))
        wait_until(bmc, lambda: hid.is_socket() and cdrom.is_socket(),
                   10, "USB sockets")
        host = stack.enter_context(running(subprocess.Popen([
            args.binaries / "qemu-system-x86_64", "-M", "pc",
            "-accel", args.accel, "-m", "512", "-display", "none",
            "-nic", "none", "-vga", "none", "-no-reboot",
            "-kernel", args.kernel.resolve(), "-initrd", "initrd",
            "-append", "console=ttyS0 panic=-1", "-serial", "file:host.log",
            "-device", "qemu-xhci,id=xh",
            "-chardev", "socket,id=hid,path=hid.sock",
            "-device", "usb-redir,chardev=hid,bus=xh.0",
            "-chardev", "socket,id=cdrom,path=cdrom.sock",
            "-device", "usb-redir,chardev=cdrom,bus=xh.0",
        ], cwd=work, stdin=subprocess.DEVNULL)))

        def ready(marker):
            for log in (host_log, work / "uart0"):
                if log.exists() and b"Kernel panic" in log.read_bytes():
                    raise RuntimeError(f"Kernel panic in {log.name}")
            return host_log.exists() and marker in host_log.read_bytes()

        wait_until(host, lambda: ready(b"GUEST_READY"), 60, "Linux initramfs")
        wait_until(bmc, lambda: guest_ready(work), 200, "X10 boot")
        password = sys.stdin.buffer.readline()
        if not password.strip():
            raise ValueError("Supply the disposable guest password on stdin")
        client = stack.enter_context(running(subprocess.Popen([
            args.capture.resolve(), "--user", "ADMIN", "--host", "127.0.0.1",
            "--web-port", "38443", "--vmedia-port", str(MEDIA_PORT),
            "--timeout", "150", "--mount-iso", "test.iso",
        ], stdin=subprocess.PIPE, cwd=work)))
        client.stdin.write(password)
        client.stdin.close()
        wait_until(client, lambda: ready(b"READ_DONE"), 120, "guest ISO read")
        digest = hashlib.sha256(payload).hexdigest().encode()
        if not ready(digest + b"  /media/verify.bin"):
            raise RuntimeError("Guest ISO payload checksum mismatch")
        print(f"PASS {len(payload)} bytes read via virtual CD-ROM", flush=True)
        client.terminate()
        if client.wait(timeout=12):
            raise RuntimeError("Virtual media client did not detach cleanly")
        wait_until(host, lambda: ready(b"CD_REMOVED"), 20, "virtual CD removal")
        print("PASS virtual CD-ROM disconnected")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("image", type=Path)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--busybox", type=Path, required=True,
                        help="Static x86-64 BusyBox executable")
    parser.add_argument("--kernel", type=Path, required=True,
                        help="x86-64 Linux kernel matching installed modules")
    parser.add_argument("--release", help="Module version (default uname -r)")
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="tcg")
    args = parser.parse_args()
    args.binaries = args.binaries.resolve()
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        initramfs(work, args.busybox, args.release,
                  ("xhci_pci", "usb_storage", "sr_mod", "isofs"), MEDIA_INIT)
        payload = os.urandom(256 * 1024)
        (work / "disc").mkdir()
        (work / "disc/verify.bin").write_bytes(payload)
        subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-r", "-J",
                        "-V", "QATEST", "-o", "test.iso", "disc"],
                       cwd=work, check=True)
        verify(args, work, payload)


if __name__ == "__main__":
    main()
