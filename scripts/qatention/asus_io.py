#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Connect ASUS MegaRAC to a disposable x86 PC and check the real I/O paths."""

import argparse
from contextlib import contextmanager, ExitStack
import hashlib
import os
import ssl
from pathlib import Path
import subprocess
import tempfile
import time

from asus import enable_dhcp, isolated_address, launch, prepare, provision, ready
from bridge import command
from initrd import initramfs
from live import running, wait_until
from power import BUTTON, RESET, GPIO, Buttons, blank, computer, connect, power_link
from x10 import export_ports

# W880 2.2.7 configfs gadgets. Leave the USB Ethernet interface disconnected.
PORTS = {"keyboard": 6, "mouse": 4, "cdrom": 2}


class AsusButtons(Buttons):
    power_good = "gpioV6"
    # Short V4 press for ACPI, long hold for immediate off.
    force_seconds = 4

    @staticmethod
    def read(gpio):
        def high(pin):
            return command(gpio, "qom-get", path=GPIO, property=pin)
        return (BUTTON if high("gpioV4") else 0) | (RESET if high("gpioI3") else 0)


@contextmanager
def board(args, work, address):
    prepare(args.archive, work / "flash.bin")
    blank(work)
    devices = export_ports([(work / (name + ".sock"), name, port)
                            for name, port in PORTS.items()])
    with ExitStack() as stack:
        vm = stack.enter_context(running(launch(
            args.binaries, work, address, args.port, work / "frame.rgb", devices)))
        gpio = connect(stack, vm, work / "bmc.qmp")
        enable_dhcp(gpio)
        # Both button lines are active low with board pull-ups.
        for pin in ("gpioV4", "gpioI3"):
            command(gpio, "qom-set", path=GPIO, property=pin, value=True)
        command(gpio, "cont")
        print(f"Booting ASUS, private log at {work}/uart0", flush=True)
        wait_until(vm, lambda: ready(work, address, args.port), 360, "ASUS HTTPS")
        yield gpio


INIT = r"""
# A 64-bit Linux input_event has a 16-byte timestamp, type, code and value.
watch_input() {
    name=$1
    while dd bs=24 count=1 of="/dev/$name" 2>/dev/null; do
        set -- $(od -An -j16 -tu2 "/dev/$name")
        [ "$#" = 4 ] || break
        case "$name:$1:$2:$3" in
            power:1:116:1) echo ACPI_POWER_BUTTON; poweroff -f ;;
            keyboard:1:57:1) echo SPACE_DOWN ;;
            keyboard:1:57:0) echo SPACE_UP ;;
            mouse:3:0:*|mouse:3:1:*) echo "MOUSE_AXIS $2 $3" ;;
            mouse:1:272:1) echo LEFT_DOWN ;;
            mouse:1:272:0) echo LEFT_UP ;;
        esac
    done
}
echo LINUX_BOOT
while [ ! -f /dev/keyboard ] || [ ! -f /dev/mouse ] || [ ! -f /dev/power ]; do
    for event in /sys/class/input/event*; do
        [ -f "$event/device/name" ] || continue
        case "$(cat "$event/device/name")" in
            "Power Button") name=power ;;
            *"Virtual Keyboard Gadget") name=keyboard ;;
            *"Virtual Mouse Gadget") name=mouse ;;
            *) continue ;;
        esac
        [ ! -f "/dev/$name" ] || continue
        touch "/dev/$name"
        watch_input "$name" < "/dev/input/${event##*/}" &
        echo "READY $name"
    done
    sleep 1
done
while true; do
    for drive in /sys/class/block/sr*; do
        [ -r "$drive/device/vendor" ] || continue
        read -r vendor < "$drive/device/vendor"
        read -r model < "$drive/device/model"
        [ "$vendor" = AMI ] && [ "$model" = "Virtual CDROM0" ] || continue
        dev="/dev/${drive##*/}"
        if mount -t iso9660 -o ro "$dev" /media 2>/dev/null; then
            sha256sum /media/verify.bin
            umount /media
            echo READ_DONE
            while [ -b "$dev" ]; do sleep 1; done
            echo CD_REMOVED
        fi
    done
    sleep 1
done
"""


def linux(args, work):
    drivers = ("button", "evdev", "xhci_pci", "usbhid", "hid_generic",
               "usb_storage", "sr_mod", "isofs")
    initramfs(work, args.busybox, args.release, drivers, INIT)
    payload = os.urandom(256 * 1024)
    (work / "disc").mkdir()
    (work / "disc/verify.bin").write_bytes(payload)
    subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-r", "-J",
                    "-o", "test.iso", "disc"], cwd=work, check=True)
    boot = ["-kernel", args.kernel.resolve(), "-initrd", "initrd",
            "-append", "console=ttyS0 panic=-1 loglevel=4",
            "-chardev", "file,id=log,path=serial,append=on",
            "-serial", "chardev:log"]
    return boot, hashlib.sha256(payload).hexdigest()


def verify(work, tick, client, digest):
    serial = work / "serial"
    status = work / "status"

    def send(action):
        client.stdin.write(action + "\n")
        client.stdin.flush()

    def check(message, state, boots, *markers, acpi=0, same=None, timeout=70):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            pid = tick()
            if client.poll() is not None:
                raise RuntimeError("QATENtion client exited")
            log = serial.read_text(errors="replace") if serial.exists() else ""
            if "Kernel panic" in log:
                raise RuntimeError("Linux guest panic")
            reports = status.read_text().splitlines()
            states = [line for line in reports if line.startswith("state ")]
            if (states[-1:] == [f"state {state}"] and bool(pid) == bool(state)
                    and log.count("LINUX_BOOT") == boots
                    and log.count("ACPI_POWER_BUTTON") == acpi
                    and all(marker in log.rsplit("LINUX_BOOT", 1)[-1]
                            for marker in markers)):
                if same is not None and same != pid:
                    raise RuntimeError("Reset replaced the VM")
                print("PASS", message, flush=True)
                return pid
        raise TimeoutError(message)

    check("standby", 0, 0)
    send("1")
    devices = ("READY keyboard", "READY mouse", "READY power")
    pid = check("power on and USB enumeration", 1, 1, *devices)
    send("press")
    check("USB Space press", 1, 1, "SPACE_DOWN")
    send("release")
    check("USB Space release", 1, 1, "SPACE_UP")
    send("move")
    check("USB absolute mouse motion", 1, 1, "MOUSE_AXIS 0 5127", "MOUSE_AXIS 1 5472")
    send("click")
    check("USB left button down", 1, 1, "LEFT_DOWN")
    send("up")
    check("USB left button up", 1, 1, "LEFT_UP")
    send("mount")
    check("virtual CD-ROM payload SHA-256", 1, 1, "READ_DONE",
          digest + "  /media/verify.bin", timeout=120)
    send("unmount")
    check("virtual CD-ROM removal", 1, 1, "CD_REMOVED")
    send("2")
    check("reset and USB re-enumeration", 1, 2, *devices, same=pid)
    send("3")
    check("ACPI shutdown", 0, 2, acpi=1)
    send("1")
    check("power on after ACPI shutdown", 1, 3, *devices, acpi=1)
    send("0")
    check("forced off without ACPI", 0, 3, acpi=1)
    send("1")
    check("cold boot after forced off", 1, 4, *devices, acpi=1)


def test_io(args, work, gpio, auth, boot, digest):
    pc = computer(args.binaries, args.accel, boot, ports=PORTS, vga="ast2600")
    with power_link(work, gpio, pc, buttons=AsusButtons()) as tick:
        with (work / "status").open("w") as out, running(subprocess.Popen(
                [args.client.resolve(), str(args.port)], cwd=work, text=True,
                stdin=subprocess.PIPE, stdout=out)) as client:
            client.stdin.write(auth)
            client.stdin.flush()
            verify(work, tick, client, digest)
            client.stdin.close()
            if client.wait(timeout=12):
                raise RuntimeError("QATENtion client shutdown failed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("archive", type=Path, help="Z890-W880-ASUS-2.2.7.zip")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--disk", type=Path, help="Boot a snapshot of a raw x86 disk")
    mode.add_argument("--client", type=Path, help="Run the asus-client I/O test")
    parser.add_argument("--kernel", type=Path)
    parser.add_argument("--busybox", type=Path)
    parser.add_argument("--release")
    parser.add_argument("--port", type=int, default=39443)
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    args = parser.parse_args()
    args.binaries = args.binaries.resolve()
    if not 1 <= args.port <= 65535:
        parser.error("invalid HTTPS port")
    if args.client and not (args.kernel and args.busybox):
        parser.error("--client requires --kernel and --busybox")
    if args.client and not hasattr(ssl.SSLSocket, "get_unverified_chain"):
        parser.error("use Linux and Python 3.13 or newer for --client")
    address = isolated_address() if args.client else "127.0.0.1"
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        if args.client:
            boot, digest = linux(args, work)
        else:
            disk = str(args.disk.resolve(strict=True)).replace(",", ",,")
            boot = ["-drive", f"file={disk},if=ide,format=raw,snapshot=on"]
        with board(args, work, address) as gpio:
            if args.client:
                _, auth = provision(work, address, args.port)
                test_io(args, work, gpio, auth, boot, digest)
            else:
                pc = computer(args.binaries, args.accel, boot, ports=PORTS,
                              vga="ast2600")
                print(f"https://{address}:{args.port}/ (Ctrl-C to stop)", flush=True)
                with power_link(work, gpio, pc, buttons=AsusButtons()) as tick:
                    while True:
                        tick()


if __name__ == "__main__":
    main()
