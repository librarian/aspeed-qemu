#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify the guest's two screen states via real Supermicro iKVM firmware."""

import argparse
from contextlib import ExitStack, contextmanager
import json
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

from bridge import command, publish
from x10 import launch


@contextmanager
def running(vm):
    try:
        yield vm
    finally:
        vm.terminate()
        try:
            vm.wait(timeout=5)
        except subprocess.TimeoutExpired:
            vm.kill()
            vm.wait()


def wait_until(vm, ready, seconds, what):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if vm.poll() is not None:
            raise RuntimeError(f"VM exited waiting for {what}")
        if ready():
            return
        time.sleep(0.1)
    raise TimeoutError(what)


def guest_ready(work):
    uart = work / "uart0"
    if not uart.exists() or b"Please press Enter" not in uart.read_bytes():
        return False
    try:
        with socket.create_connection(("127.0.0.1", 38443), 1):
            return True
    except OSError:
        return False


def check(args, work, host, stream):
    source = work / "frame.rgb"

    def screen(rgb):
        publish(stream, work, source)
        return source.read_bytes() == rgb * (640 * 480)

    if args.usb_key:
        def attached():
            return command(stream, "qom-get",
                           path="/machine/peripheral/firmware-hid",
                           property="attached")

        wait_until(host, attached, 15, "USB HID attachment")
    wait_until(host, lambda: screen(b"\0\xff\0"), 30, "green host VGA")
    password = sys.stdin.buffer.readline()
    if not password.strip():
        raise ValueError("Supply the disposable guest password on stdin")
    if args.usb_key:
        with running(subprocess.Popen([args.usb_key],
                                      stdin=subprocess.PIPE)) as client:
            client.stdin.write(password)
            client.stdin.close()
            end = time.monotonic() + 35
            while client.poll() is None:
                if time.monotonic() >= end:
                    raise TimeoutError("USB iKVM client")
                publish(stream, work, source)
                time.sleep(0.1)
            if client.returncode or not screen(b"\0\0\xff"):
                raise RuntimeError("USB keyboard round trip failed")
    else:
        check_video(args, work, host, stream, password, screen)
    serial = (work / "uart0").read_bytes()
    if any(s in serial for s in (b"Internal error:", b"Unhandled fault:",
                                  b"Segmentation fault", b"Kernel panic")):
        raise RuntimeError("Firmware reported a fault")


def check_video(args, work, host, stream, password, screen):
    for color, channel in [("green", 1), ("blue", 0)]:
        if color == "blue":
            command(stream, "send-key", keys=[{"type": "qcode", "data": "spc"}])
            wait_until(host, lambda: screen(b"\0\0\xff"), 10, "blue host VGA")
        output = work / f"{color}.bmp"
        subprocess.run([
            args.capture, "--user", "ADMIN", "--host", "127.0.0.1",
            "--web-port", "38443", "--timeout", "20", "--output", output,
        ], input=password, check=True, timeout=40, stdout=subprocess.DEVNULL)
        data = output.read_bytes()
        offset, _, w, h, _, depth = struct.unpack_from("<IIIIHH", data, 10)
        pixels = data[offset:]
        first = pixels[:3]
        if (data[:2] != b"BM" or (w, h, depth) != (640, 480, 24)
                or len(first) != 3 or pixels != first * (w * h)
                or first[channel] < 230 or sum(first) - first[channel] > 15):
            raise RuntimeError(f"Wrong decoded {color} frame")
        print(f"PASS Supermicro iKVM {color} {w}x{h}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("image", type=Path)
    parser.add_argument("qatention", type=Path, help="QATENtion source tree")
    parser.add_argument("--capture", type=Path)
    parser.add_argument("--usb-key", type=Path, metavar="PROGRAM",
                        help="Use the QATENtion usb-key helper for Space")
    parser.add_argument("--accel", choices=["tcg", "kvm"], default="tcg")
    args = parser.parse_args()
    args.binaries = args.binaries.resolve()
    args.capture = args.capture or args.qatention / "build/qatention-capture"
    with tempfile.TemporaryDirectory() as tmp, ExitStack() as stack:
        work = Path(tmp)
        subprocess.run(["nasm", "-f", "bin", "-o", work / "boot.img",
                        args.qatention / "tests/qemu_guest.asm"], check=True)
        source = work / "frame.rgb"
        source.write_bytes(bytes(640 * 480 * 3))
        usb = work / "hid.sock" if args.usb_key else None
        bmc = stack.enter_context(running(
            launch(args.binaries, args.image, source, work, usb)))
        wait_until(bmc, lambda: guest_ready(work), 200, "X10 boot")
        devices = []
        machine = "pc"
        if usb:
            # usbredir starts its handshake only while the host is running.
            # Allow time for the firmware to enumerate during the BIOS scan.
            (work / "usb-wait").write_bytes(struct.pack("<I", 2000))
            if args.accel == "tcg":
                # SeaBIOS can stall in SMM polling the USB boot keyboard.
                machine = "pc,smm=off"
            devices = [
                "-fw_cfg", "name=etc/usb-time-sigatt,file=usb-wait",
                "-device", "qemu-xhci,id=xh",
                "-chardev", "socket,id=hid,path=hid.sock,reconnect-ms=500",
                "-device", "usb-redir,id=firmware-hid,chardev=hid,bus=xh.0",
            ]
        with running(subprocess.Popen([
            args.binaries / "qemu-system-x86_64", "-M", machine,
            "-accel", args.accel,
            "-m", "64", "-display", "none", "-nic", "none", "-vga", "none",
            "-device", "ast2400-vga,vgamem_mb=8",
            "-drive", "file=boot.img,if=ide,format=raw,snapshot=on",
            "-device", "ipmi-bmc-sim,id=bmc",
            "-device", "isa-ipmi-kcs,bmc=bmc,ioport=0xca2",
            *devices,
            "-qmp", "unix:qmp,server=on,wait=off",
        ], cwd=work, stdin=subprocess.DEVNULL)) as host:
            wait_until(host, (work / "qmp").is_socket, 10, "QMP")
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(10)
                sock.connect(str(work / "qmp"))
                with sock.makefile("rwb") as stream:
                    if "QMP" not in json.loads(stream.readline()):
                        raise RuntimeError("Missing QMP greeting")
                    command(stream, "qmp_capabilities")
                    check(args, work, host, stream)


if __name__ == "__main__":
    main()
