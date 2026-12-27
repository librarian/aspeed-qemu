#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Supermicro AST2600 firmware and a disposable x86 Linux host."""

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
from x10 import export_ports

# ZIP SHA-256, BMC package name and raw flash SHA-256.
IMAGES = {
    "X12": ("1d566ff0a64e407cf2e9e3e26e1c266db7224b62c78911c0a146b8240b4e37c0",
            "BMC_X12AST2600-F201MS_20260911_01.06.18_STDsph",
            "93409d14be6131182f56a5c55fa3ecad8e19caf5da834c1215117b6a10774125"),
    "X13": ("f68b60f9e081335ff295a41fbe7d1028b8a74571a59b78c321f9082df746931b",
            "BMC_X13AST2600-F201MS_20260911_01.04.23_STDsph",
            "38ad946ff2c12cc59f3976923f2e8693c991f73ef4497d831feb77065bf44b2e"),
}
PORTS = {"hid": 1, "cdrom": 3}


def prepare(board, archive, flash):
    expected, stem, raw = IMAGES[board]
    with archive.open("rb") as source:
        if hashlib.file_digest(source, "sha256").hexdigest() != expected:
            raise ValueError(f"{board} package SHA-256 mismatch")
        with ZipFile(source) as package:
            if board == "X12":  # System bundle including a separate BMC ZIP.
                with ZipFile(io.BytesIO(package.read(stem + ".zip"))) as bmc:
                    image = bmc.read(f"{stem}/{stem}.bin")
            else:
                image = package.read(stem + ".bin")
    if hashlib.sha256(image).hexdigest() != raw:
        raise ValueError(f"{board} flash SHA-256 mismatch")
    flash.write_bytes(image)


class SupermicroButtons(Buttons):
    power_good = "gpioE2"

    @staticmethod
    def read(gpio):
        # H2 and H3 are active-low power and reset. Normalize to E2/E3.
        return command(gpio, "qom-get", path=GPIO, property="gpio-set[1]") >> 24


def ready(port):
    # Only the loopback forwarding port of this disposable factory image.
    web = HTTPSConnection("127.0.0.1", port, timeout=4,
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
    with tempfile.TemporaryDirectory() as tmp, ExitStack() as stack:
        work = Path(tmp)
        prepare(args.board, args.archive, work / "flash.bin")
        boot, digest = linux(args, work, supermicro=True)
        blank(work)
        devices = export_ports([(work / (name + ".sock"), name, port)
                                for name, port in PORTS.items()])
        vm = stack.enter_context(running(launch(
            args.binaries, work, "127.0.0.1", args.port, work / "frame.rgb", devices)))
        gpio = connect(stack, vm, work / "bmc.qmp")
        for pin in ("gpioH2", "gpioH3"):
            command(gpio, "qom-set", path=GPIO, property=pin, value=True)
        command(gpio, "cont")
        print(f"Booting {args.board} on AST2600", flush=True)
        wait_until(vm, lambda: ready(args.port), 360, "Supermicro Redfish")
        print("PASS Supermicro HTTPS and Redfish", flush=True)
        auth = json.dumps({"username": "ADMIN", "password": "ADMIN"}) + "\n"
        test_io(args, work, gpio, auth, boot, digest, PORTS, SupermicroButtons(),
                supermicro=True)


if __name__ == "__main__":
    main()
