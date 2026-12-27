#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Connect ASUS MegaRAC to a disposable x86 PC and check the real I/O paths."""

import argparse
from contextlib import contextmanager, ExitStack
from pathlib import Path
import ssl
import tempfile

from ast2600_io import linux, test_io
from asus import enable_dhcp, isolated_address, launch, prepare, provision, ready
from bridge import command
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
                test_io(args, work, gpio, auth, boot, digest, PORTS, AsusButtons())
            else:
                pc = computer(args.binaries, args.accel, boot, ports=PORTS,
                              vga="ast2600")
                print(f"https://{address}:{args.port}/ (Ctrl-C to stop)", flush=True)
                with power_link(work, gpio, pc, buttons=AsusButtons()) as tick:
                    while True:
                        tick()


if __name__ == "__main__":
    main()
