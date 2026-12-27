#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot a disposable Supermicro 4.07 BMC with video and optional USB."""

import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

IMAGE_SHA256 = "759f44c57786a886111378ceae9f990900fae9529b49239466a44207297309da"


def prepare(image, destination):
    data = bytearray(image.read_bytes())
    if hashlib.sha256(data).hexdigest() != IMAGE_SHA256:
        raise ValueError("Expected the X10 AST2400 C001MS 4.07 STD raw image")
    # Equivalent to mkenvimage -s 65536. Only the private copy is changed.
    values = [
        "bootargs=", "bootcmd=bootm 21400000", "bootdelay=3", "baudrate=115200",
        "ethaddr=52:54:00:12:34:56", "eth1addr=52:54:00:12:34:57",
        "ipaddr=10.0.2.15", "serverip=10.0.2.2", "gatewayip=10.0.2.2",
        "netmask=255.255.255.0", 'bootfile="all.bin"', "eeprom=n",
        "verify=y", "fullspeed=n",
    ]
    env = ("\0".join(values) + "\0\0").encode().ljust(65532, b"\xff")
    data[0x1fc0000:0x1fd0000] = struct.pack("<I", zlib.crc32(env)) + env
    destination.write_bytes(data)


def usb_devices(path):
    if path is None:
        return []
    if path.exists() or path.is_symlink():
        raise FileExistsError(path)
    if path.parent.stat().st_mode & 0o077:
        raise ValueError("Use a private USB socket directory (mode 0700)")
    return [
        "-device", "usb-export-hc,id=ux",
        "-device", "aspeed.vhub-hub,vhub=/machine/soc/vhub,bus=ux.0,port=1",
        "-chardev", "socket,id=hid,server=on,wait=off,path="
                     + str(path.absolute()).replace(",", ",,"),
        "-device", "usb-redir-export,hc=ux,port=1.1,chardev=hid",
    ]


def launch(binaries, image, source, work, usb=None):
    prepare(image, work / "flash.bin")
    return subprocess.Popen([
        binaries / "qemu-system-arm",
        "-M", "supermicrox11-bmc,video-source=" + str(source).replace(",", ",,"),
        "-m", "128M", "-accel", "tcg", "-display", "none", "-monitor", "none",
        *usb_devices(usb),
        "-no-reboot", "-serial", "file:uart0",
        "-sandbox", "on,obsolete=deny,elevateprivileges=deny,spawn=deny,resourcecontrol=deny",
        "-drive", "file=flash.bin,format=raw,if=mtd,snapshot=on",
        "-nic", "user,id=first,restrict=on",
        "-nic", "user,id=second,net=10.0.3.0/24,restrict=on,"
                "hostfwd=tcp:127.0.0.1:38443-:443,hostfwd=tcp:127.0.0.1:5900-:5900",
    ], cwd=work, stdin=subprocess.DEVNULL)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("image", type=Path)
    parser.add_argument("source", type=Path)
    parser.add_argument("--usb", type=Path, metavar="SOCKET",
                        help="Export keyboard and mouse via usbredir")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        with launch(args.binaries.resolve(), args.image,
                    args.source.absolute(), Path(tmp), args.usb) as vm:
            try:
                print(f"Private boot log at {tmp}/uart0", flush=True)
                raise SystemExit(vm.wait())
            finally:
                vm.terminate()


if __name__ == "__main__":
    main()
