#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Supermicro AST2400 or AST2600 firmware and a disposable x86 Linux host."""

import argparse
from contextlib import ExitStack
import hashlib
from http.client import HTTPSConnection, HTTPException
import io
import json
from pathlib import Path
import ssl
import tempfile
from zipfile import ZipFile

from ast2600_io import linux, test_io
from asus import launch
from bridge import command
from live import running, wait_until
from power import GPIO, Buttons, blank, connect
from x10 import export_ports, launch_prepared, write_flash

# ZIP SHA-256, BMC package name and raw flash SHA-256.
IMAGES = {
    "X11": ("574007732428112616669f3435caa0ac761c5ae2e98279fa3f993f530a32b4e9",
            "BMC_X11AST2400-3101MS_20260716_1.82_STDsp",
            "56cdbe35b1c149b17a10d9a649eed9f9b80b5862ceb3f604efb481e0f38d524b"),
    "X12": ("1d566ff0a64e407cf2e9e3e26e1c266db7224b62c78911c0a146b8240b4e37c0",
            "BMC_X12AST2600-F201MS_20260911_01.06.18_STDsph",
            "93409d14be6131182f56a5c55fa3ecad8e19caf5da834c1215117b6a10774125"),
    "X13": ("f68b60f9e081335ff295a41fbe7d1028b8a74571a59b78c321f9082df746931b",
            "BMC_X13AST2600-F201MS_20260911_01.04.23_STDsph",
            "38ad946ff2c12cc59f3976923f2e8693c991f73ef4497d831feb77065bf44b2e"),
    "X14": ("2098aaebed4da82e0335da715c54e5f50905258e4bbc837aea579b14db86279b",
            "BMC_X14AST2600-C601MS_20260505_01.03.11.01_STDsph",
            "9114f3a10e40f645608d333bdbfeb81a3c4e918a3c7ef8888b943148a614ce9b"),
}
PORTS = {"hid": 1, "cdrom": 3}


def prepare(board, archive, flash):
    expected, stem, raw = IMAGES[board]
    with archive.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != expected:
            raise ValueError(f"{board} package SHA-256 mismatch")
        with ZipFile(source) as package:
            if board in ("X11", "X12"):  # System bundle including a separate BMC ZIP.
                with ZipFile(io.BytesIO(package.read(stem + ".zip"))) as bmc:
                    image = bmc.read(f"{stem}/{stem}.bin")
            else:
                image = package.read(stem + ".bin")
    if hashlib.sha256(image).hexdigest() != raw:
        raise ValueError(f"{board} flash SHA-256 mismatch")
    if board == "X11":
        write_flash(bytearray(image), flash)
    else:
        flash.write_bytes(image)


class SupermicroButtons(Buttons):
    power_good = "gpioE2"

    @staticmethod
    def read(gpio):
        # H2 and H3 are active-low power and reset. Normalize to E2/E3.
        return command(gpio, "qom-get", path=GPIO, property="gpio-set[1]") >> 24


def ready(port, timeout=4):
    # Only the loopback forwarding port of this disposable factory image.
    web = HTTPSConnection("127.0.0.1", port, timeout=timeout,
                          context=ssl._create_unverified_context())
    try:
        web.request("GET", "/redfish/v1/")
        root = web.getresponse()
        return root.status == 200 and json.load(root).get("Vendor") == "Supermicro"
    except (OSError, HTTPException, ValueError):
        return False
    finally:
        web.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("board", choices=IMAGES)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--busybox", type=Path, required=True)
    parser.add_argument("--release")
    parser.add_argument("--port", type=int, default=39443)
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg")
    args = parser.parse_args()
    args.binaries = args.binaries.resolve()
    if not 1 <= args.port <= 65535:
        parser.error("invalid HTTPS port")
    if args.board == "X11" and args.port == 5900:
        parser.error("X11 reserves port 5900 for Java iKVM")
    if args.board == "X11":
        import x11_share
        x11_share.isolate()
    with tempfile.TemporaryDirectory() as tmp, ExitStack() as stack:
        work = Path(tmp)
        prepare(args.board, args.archive, work / "flash.bin")
        boot, digest = linux(args, work, supermicro=True)
        blank(work)
        auth = json.dumps({"username": "ADMIN", "password": "ADMIN"}) + "\n"
        if args.board == "X11":
            samba = stack.enter_context(running(x11_share.serve(work)))
            vm = stack.enter_context(running(launch_prepared(
                args.binaries, work / "frame.rgb", work, work / "hid.sock",
                work / "cdrom.sock", True, args.port, private_share=True)))
            print("Booting X11 on AST2400", flush=True)
            gpio = connect(stack, vm, work / "bmc.qmp")
            wait_until(vm, lambda: b"Please press Enter" in (work / "uart0").read_bytes(),
                       360, "X11 services")
            if samba.poll() is not None:
                raise RuntimeError("Private X11 Samba server exited")
            x11_share.configure(args.port)
            test_io(args, work, gpio, auth, boot, digest, ["hid", "cdrom"], Buttons(),
                    supermicro=True)
            return
        # X14 binds the composite keyboard/mouse to port 6. Keep its USB
        # network adapter (port 1) disconnected from the isolated PC.
        ports = {"hid": 6, "cdrom": 2} if args.board == "X14" else PORTS
        devices = export_ports([(work / (name + ".sock"), name, port)
                                for name, port in ports.items()])
        vm = stack.enter_context(running(launch(
            args.binaries, work, "127.0.0.1", args.port, work / "frame.rgb", devices,
            flash_model="w25q01jvq" if args.board == "X14" else None,
            dedicated_only=args.board == "X14")))
        gpio = connect(stack, vm, work / "bmc.qmp")
        for pin in ("gpioH2", "gpioH3"):
            command(gpio, "qom-set", path=GPIO, property=pin, value=True)
        command(gpio, "cont")
        print(f"Booting {args.board} on AST2600", flush=True)
        # OpenBMC's first service-root response can take several seconds.
        timeout = 15 if args.board == "X14" else 4
        wait_until(vm, lambda: ready(args.port, timeout), 360, "Supermicro Redfish")
        print("PASS Supermicro HTTPS and Redfish", flush=True)
        test_io(args, work, gpio, auth, boot, digest, ports, SupermicroButtons(),
                supermicro=True)


if __name__ == "__main__":
    main()
