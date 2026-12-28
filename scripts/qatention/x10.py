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
    write_flash(data, destination)


def write_flash(data, destination):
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


MEDIA_PORT = 38623


def usb_devices(path=None, media=None):
    if path is None and media is None:
        return []
    if path and media and path.resolve() == media.resolve():
        raise ValueError("Use separate sockets for HID and virtual media")
    return export_ports([(path, "hid", 1), (media, "cdrom", 2)])


def export_ports(ports):
    devices = [
        "-device", "usb-export-hc,id=ux",
        "-device", "aspeed.vhub-hub,vhub=/machine/soc/vhub,bus=ux.0,port=1",
    ]
    for socket, name, port in ports:
        if socket is None:
            continue
        if socket.exists() or socket.is_symlink():
            raise FileExistsError(socket)
        if socket.parent.stat().st_mode & 0o077:
            raise ValueError("Use a private USB socket directory (mode 0700)")
        devices += [
            "-chardev", f"socket,id={name},server=on,wait=off,path="
                         + str(socket.absolute()).replace(",", ",,"),
            "-device", f"usb-redir-export,hc=ux,port=1.{port},chardev={name}",
        ]
    return devices


def launch(binaries, image, source, work, usb=None, media=None, qmp=False):
    prepare(image, work / "flash.bin")
    return launch_prepared(binaries, source, work, usb, media, qmp)


def launch_prepared(binaries, source, work, usb, media, qmp, port=38443, *,
                    private_share=False):
    forward = (f"hostfwd=tcp:127.0.0.1:{port}-:443,"
               "hostfwd=tcp:127.0.0.1:5900-:5900")
    if media and not private_share:
        forward += f",hostfwd=tcp:127.0.0.1:{MEDIA_PORT}-:623"
    if not private_share:
        forward = "restrict=on," + forward
    return subprocess.Popen([
        binaries / "qemu-system-arm",
        "-M", "supermicrox11-bmc,video-source=" + str(source).replace(",", ",,"),
        "-m", "128M", "-accel", "tcg", "-display", "none", "-monitor", "none",
        *usb_devices(usb, media),
        *(["-qmp", "unix:bmc.qmp,server=on,wait=off"] if qmp else []),
        "-no-reboot", "-serial", "file:uart0",
        "-sandbox", "on,obsolete=deny,elevateprivileges=deny,spawn=deny,resourcecontrol=deny",
        "-drive", "file=flash.bin,format=raw,if=mtd,snapshot=on",
        "-nic", "user,id=first,restrict=on",
        "-nic", "user,id=second,net=10.0.3.0/24," + forward,
    ], cwd=work, stdin=subprocess.DEVNULL)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("image", type=Path)
    parser.add_argument("source", type=Path)
    parser.add_argument("--usb", type=Path, metavar="SOCKET",
                        help="Export keyboard and mouse via usbredir")
    parser.add_argument("--media", type=Path, metavar="SOCKET",
                        help="Export CD-ROM and forward TCP 38623 to 623")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        with launch(args.binaries.resolve(), args.image,
                    args.source.absolute(), Path(tmp),
                    args.usb, args.media) as vm:
            try:
                print(f"Private boot log at {tmp}/uart0", flush=True)
                raise SystemExit(vm.wait())
            finally:
                vm.terminate()


if __name__ == "__main__":
    main()
