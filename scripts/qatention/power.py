#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the X10 BMC with an initially powered-off, disposable x86 PC."""

import argparse
from contextlib import contextmanager, ExitStack
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time

from bridge import command, publish
from live import guest_ready, running, wait_until
from x10 import launch

GPIO = "/machine/soc/gpio"
BUTTON = 1 << 2  # E2, active low
RESET = 1 << 3   # E3, active low


class Buttons:
    """Decode X10 4.07 pulses. The first power press can start low."""

    power_good = "gpioC0"
    # X10 holds E2 for 4s for ACPI and 6s for forced off.
    force_seconds = 5

    @staticmethod
    def read(gpio):
        return command(gpio, "qom-get", path=GPIO, property="gpio-set[1]")

    def __init__(self):
        self.last = None
        self.pressed = None
        self.started_on = False

    def sample(self, pins, powered, now):
        previous, self.last = self.last, pins
        if previous is None:
            return None
        if previous & BUTTON and not pins & BUTTON:
            self.pressed = now
            self.started_on = powered
        if pins & BUTTON and not previous & BUTTON:
            start, self.pressed = self.pressed, None
            if not powered:
                # A guest that exited during a press must stay off.
                if start is None or not self.started_on:
                    return "on"
            elif start is not None and self.started_on:
                return "off" if now - start >= self.force_seconds else "acpi"
        if powered and previous & RESET and not pins & RESET:
            return "reset"
        return None


def connect(stack, vm, path):
    wait_until(vm, path.is_socket, 10, "QMP socket")
    sock = stack.enter_context(socket.socket(socket.AF_UNIX))
    sock.settimeout(5)
    sock.connect(str(path))
    stream = stack.enter_context(sock.makefile("rwb"))
    if "QMP" not in json.loads(stream.readline()):
        raise RuntimeError("Missing QMP greeting")
    command(stream, "qmp_capabilities")
    return stream


def blank(work):
    raw = work / "black.rgb"
    raw.write_bytes(bytes(640 * 480 * 3))
    raw.replace(work / "frame.rgb")


def computer(binaries, accel, boot, media=False, *, ports=None, vga="ast2400"):
    if ports is None:
        ports = ["hid", "cdrom"] if media else ["hid"]
    devices = ["-device", "qemu-xhci,id=xh"]
    for name in ports:
        devices += [
            "-chardev", f"socket,id={name},path={name}.sock,reconnect-ms=500",
            "-device", f"usb-redir,chardev={name},bus=xh.0",
        ]
    return [
        binaries / "qemu-system-x86_64", "-M", "pc", "-accel", accel,
        "-m", "512", "-display", "none", "-nic", "none", "-vga", "none",
        "-device", f"{vga}-vga,vgamem_mb=8",
        "-qmp", "unix:pc.qmp,server=on,wait=off",
        *devices, *boot,
    ]


@contextmanager
def board(work, binaries, image, accel, boot, media=False):
    """Yield a polling function that returns the powered PC's PID or None."""
    blank(work)
    source = work / "frame.rgb"
    cd = work / "cdrom.sock" if media else None
    with ExitStack() as stack:
        bmc = stack.enter_context(running(launch(
            binaries, image, source, work, work / "hid.sock", cd, qmp=True)))
        gpio = connect(stack, bmc, work / "bmc.qmp")
        wait_until(bmc, lambda: guest_ready(work), 200, "X10 boot")
        args = computer(binaries, accel, boot, media)
        with power_link(work, gpio, args) as tick:
            yield tick


@contextmanager
def power_link(work, gpio, args, clock=time.monotonic, *, buttons=None):
    with ExitStack() as pc:
        if buttons is None:
            buttons = Buttons()
        host = monitor = None
        frame = 0

        def power_good(level):
            command(gpio, "qom-set", path=GPIO, property=buttons.power_good, value=level)
            print("Host on" if level else "Host off", flush=True)

        def stop():
            nonlocal host, monitor
            pc.close()
            host = monitor = None
            blank(work)
            power_good(False)

        def tick():
            nonlocal host, monitor, frame
            if host and host.poll() is not None:
                stop()
            pins = buttons.read(gpio)
            now = clock()
            action = buttons.sample(pins, host is not None, now)
            if action == "on":
                path = work / "pc.qmp"
                path.unlink(missing_ok=True)
                host = pc.enter_context(running(subprocess.Popen(
                    args, cwd=work,
                    stdin=subprocess.DEVNULL)))
                monitor = connect(pc, host, path)
                power_good(True)
            elif action == "off":
                stop()
            if host:
                try:
                    if action == "reset":
                        command(monitor, "system_reset")
                    elif action == "acpi":
                        command(monitor, "system_powerdown")
                    if now >= frame:
                        publish(monitor, work, work / "frame.rgb")
                        frame = now + 0.1
                except (OSError, json.JSONDecodeError):
                    # An ACPI shutdown can close QMP during a frame.
                    host.wait(timeout=3)
                    stop()
            time.sleep(0.02)
            return host.pid if host else None

        power_good(False)
        tick()
        yield tick


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("image", type=Path)
    parser.add_argument("disk", type=Path, help="Bootable raw PC disk")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    parser.add_argument("--media", action="store_true")
    args = parser.parse_args()
    disk = str(args.disk.resolve(strict=True)).replace(",", ",,")
    boot = ["-drive", f"file={disk},if=ide,format=raw,snapshot=on"]
    with tempfile.TemporaryDirectory() as tmp:
        with board(Path(tmp), args.binaries.resolve(), args.image,
                   args.accel, boot, args.media) as tick:
            while True:
                tick()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
