#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify X10 power control and feedback with QATENtion and Linux."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from initrd import initramfs
from live import running
from power import board


POWER_INIT = """
for event in /sys/class/input/event*; do
    [ "$(cat "$event/device/name")" = "Power Button" ] || continue
    echo POWER_READY
    while dd bs=24 count=1 of=/dev/key 2>/dev/null; do
        # x86-64 input_event: EV_KEY, KEY_POWER, press.
        set -- $(od -An -j16 -tu2 /dev/key)
        if [ "$1" = 1 ] && [ "$2" = 116 ] && [ "$3" = 1 ]; then
            echo ACPI_POWER_BUTTON
            poweroff -f
        fi
    done < /dev/input/${event##*/}
done
echo NO_POWER_BUTTON
while true; do sleep 10; done
"""


def verify(tick, client, work):
    serial = work / "serial"
    status = work / "status"

    def send(code):
        client.stdin.write(f"{code}\n".encode())
        client.stdin.flush()

    def check(message, state, boots, acpi, prior=None):
        end = time.monotonic() + 55
        while time.monotonic() < end:
            pid = tick()
            if client.poll() is not None:
                raise RuntimeError("QATENtion client exited")
            log = serial.read_bytes() if serial.exists() else b""
            if b"Kernel panic" in log or b"NO_POWER_BUTTON" in log:
                raise RuntimeError("Linux power test guest failed")
            if (log.count(b"POWER_READY") == boots
                    and log.count(b"ACPI_POWER_BUTTON") == acpi
                    and bool(pid) == (state == "on")
                    and status.read_text().splitlines()[-1:] == [state]):
                if prior is not None and prior != pid:
                    raise RuntimeError("Reset replaced the VM")
                print("PASS", message, flush=True)
                return pid
        raise TimeoutError(message)

    check("initial standby", "off", 0, 0)
    send(1)
    pid = check("power on and Linux boot", "on", 1, 0)
    send(2)
    check("reset and second boot in the same VM", "on", 2, 0, pid)
    send(3)
    check("guest handled ACPI power button", "off", 2, 1)
    send(1)
    check("power on after ACPI shutdown", "on", 3, 1)
    send(0)
    check("forced off without ACPI", "off", 3, 1)
    send(1)
    check("cold boot after forced off", "on", 4, 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("image", type=Path)
    parser.add_argument("client", type=Path)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--busybox", type=Path, required=True)
    parser.add_argument("--release")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    args = parser.parse_args()
    password = sys.stdin.buffer.readline()
    if not password.strip():
        raise ValueError("Supply the disposable guest password on stdin")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        initramfs(work, args.busybox, args.release, ("button", "evdev"),
                  POWER_INIT)
        boot = ["-kernel", args.kernel.resolve(), "-initrd", "initrd",
                "-append", "console=ttyS0 panic=-1",
                "-chardev", "file,id=log,path=serial,append=on",
                "-serial", "chardev:log"]
        with board(work, args.binaries.resolve(), args.image,
                   args.accel, boot, media=True) as tick:
            with (work / "status").open("wb") as output, running(
                subprocess.Popen([args.client.resolve()], cwd=work,
                                 stdin=subprocess.PIPE, stdout=output)
            ) as client:
                client.stdin.write(password)
                client.stdin.flush()
                verify(tick, client, work)
                client.stdin.close()
                if client.wait(timeout=10):
                    raise RuntimeError("QATENtion client failed to close")


if __name__ == "__main__":
    main()
