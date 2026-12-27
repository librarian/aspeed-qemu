# SPDX-License-Identifier: GPL-2.0-or-later
"""QATENtion input, media and power checks shared by AST2600 boards."""

import hashlib
import os
import subprocess
import time

from initrd import initramfs
from live import running
from power import computer, power_link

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
            keyboard:1:57:0) echo SPACE_UP
                if [ "$board" = smci ]; then printf '\033[44m\033[2J' > /dev/tty0; fi ;;
            mouse:3:0:*|mouse:3:1:*) echo "MOUSE_AXIS $2 $3" ;;
            mouse:1:272:1) echo LEFT_DOWN ;;
            mouse:1:272:0) echo LEFT_UP ;;
        esac
    done
}
if [ "$board" = smci ]; then printf '\033[42m\033[2J' > /dev/tty0; fi
echo LINUX_BOOT
while [ ! -f /dev/keyboard ] || [ ! -f /dev/mouse ] || [ ! -f /dev/power ]; do
    for event in /sys/class/input/event*; do
        [ -f "$event/device/name" ] || continue
        case "$(cat "$event/device/name")" in
            "Power Button") name=power ;;
            *"Virtual Keyboard Gadget") name=keyboard ;;
            *"Virtual Mouse Gadget") name=mouse ;;
            *"SMCI HID KM")
                if [ -e "$event/device/mouse0" ]; then name=mouse; else name=keyboard; fi ;;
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
        if [ "$board" = smci ]; then
            [ "$vendor" != QEMU ] || continue
        else
            [ "$vendor" = AMI ] && [ "$model" = "Virtual CDROM0" ] || continue
        fi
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


def linux(args, work, *, supermicro=False):
    drivers = ("button", "evdev", "xhci_pci", "usbhid", "hid_generic",
               "usb_storage", "sr_mod", "isofs")
    board = "smci" if supermicro else "asus"
    initramfs(work, args.busybox, args.release, drivers, f"board={board}\n" + INIT)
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


def verify(work, tick, client, digest, supermicro):
    serial = work / "serial"
    status = work / "status"

    def send(action):
        client.stdin.write(action + "\n")
        client.stdin.flush()

    def check(message, state, boots, *markers, acpi=0, same=None, timeout=90, video=None):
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
                    and (not video or video in reports)
                    and log.count("LINUX_BOOT") == boots
                    and log.count("ACPI_POWER_BUTTON") == acpi
                    and all(marker in log.rsplit("LINUX_BOOT", 1)[-1]
                            for marker in markers)):
                if same is not None and same != pid:
                    raise RuntimeError("Reset replaced the VM")
                print("PASS", message, flush=True)
                return pid
        raise TimeoutError(message)

    if not supermicro:
        check("standby", 0, 0)
        send("1")
    devices = ("READY keyboard", "READY mouse", "READY power")
    pid = check("Linux boot and USB enumeration", 1, 1, *devices)
    if supermicro:
        check("iKVM green Linux console", 1, 1, video="green")
    send("press")
    check("USB Space press", 1, 1, "SPACE_DOWN")
    send("release")
    check("USB Space release", 1, 1, "SPACE_UP")
    if supermicro:
        check("iKVM blue console after Space", 1, 1, video="blue")
    send("move")
    x, y = (5120, 5456) if supermicro else (5127, 5472)
    check("USB absolute mouse motion", 1, 1, f"MOUSE_AXIS 0 {x}", f"MOUSE_AXIS 1 {y}")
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


def test_io(args, work, gpio, auth, boot, digest, ports, buttons, *, supermicro=False):
    cmd = [args.client.resolve(), str(args.port)]
    if supermicro:
        cmd.append("--supermicro")
    pc = computer(args.binaries, args.accel, boot, ports=ports, vga="ast2600")
    with power_link(work, gpio, pc, buttons=buttons, initially_on=supermicro) as tick:
        if supermicro:
            # Opening the first viewer in standby can drop the WebSocket on
            # first power-up. Start with live VGA, then exercise both cold boots.
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline:
                if not tick():
                    raise RuntimeError("Host exited before boot")
                serial = work / "serial"
                if serial.exists() and "LINUX_BOOT" in serial.read_text(errors="replace"):
                    break
            else:
                raise TimeoutError("Initial host boot")
        with (work / "status").open("w") as out, running(subprocess.Popen(
                cmd, cwd=work, text=True,
                stdin=subprocess.PIPE, stdout=out)) as client:
            client.stdin.write(auth)
            client.stdin.flush()
            verify(work, tick, client, digest, supermicro)
            client.stdin.close()
            if client.wait(timeout=12):
                raise RuntimeError("QATENtion client shutdown failed")
            if supermicro:
                print("PASS Redfish logout", flush=True)
