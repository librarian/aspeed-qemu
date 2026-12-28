#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Boot a disposable ASUS Pro WS W880-ACE SE MegaRAC BMC."""

import argparse
from contextlib import ExitStack
import hashlib
from http.client import HTTPSConnection, HTTPException
from http.cookies import SimpleCookie
import json
import os
from pathlib import Path
import secrets
import ssl
import subprocess
import tempfile
from urllib.parse import urlencode
import zipfile

from bridge import command, publish
from live import running, wait_until
from power import connect

ARCHIVE_SHA256 = "c3f0764983a22a761257841cc4c509581e8a1bb3eae1523c10d53fe1fe8d9757"
IMAGE = "Z890-W880-ASUS-2.2.7/Image/Z890-W880227.ima_enc"
FLASH_SIZE = 64 * 1024 * 1024


def prepare(archive, destination):
    with archive.open("rb") as source:
        digest = hashlib.sha256()
        for block in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(block)
        if digest.hexdigest() != ARCHIVE_SHA256:
            raise ValueError("Expected the ASUS Z890-W880 2.2.7 ZIP")
        with zipfile.ZipFile(source) as package:
            # The update package appends a 264-byte trailer after SPI NOR.
            destination.write_bytes(package.read(IMAGE)[:FLASH_SIZE])


def enable_dhcp(stream):
    # With the dedicated management IP jumper low the BMC discards its
    # DHCP lease and switches to 10.10.10.10 during service startup.
    command(stream, "qom-set", path="/machine/soc/gpio_1_8v",
            property="gpio18D4", value=True)


def launch(binaries, work, address, port, source, devices=(), *,
           flash_model=None, dedicated_only=False):
    machine = "ast2600-evb"
    # X14 bonds its dedicated and shared interfaces. Keep the second MAC
    # off SLIRP so it cannot acquire the lease intended for the first.
    secondary = "hubport,hubid=1" if dedicated_only else "user,restrict=on,net=10.0.3.0/24"
    if flash_model:
        machine += ",fmc-model=" + flash_model
    if source:
        machine += ",video-source=" + str(source).replace(",", ",,")
    return subprocess.Popen([
        binaries / "qemu-system-arm", "-M", machine, "-m", "1024M",
        "-accel", "tcg", "-display", "none", "-monitor", "none",
        "-no-reboot", "-serial", "file:uart0", *devices,
        "-S", "-qmp", "unix:bmc.qmp,server=on,wait=off",
        "-sandbox", "on,obsolete=deny,elevateprivileges=deny,spawn=deny,resourcecontrol=deny",
        "-drive", "file=flash.bin,format=raw,if=mtd,snapshot=on",
        "-nic", f"user,restrict=on,hostfwd=tcp:{address}:{port}-:443",
        "-nic", secondary,
        "-nic", "user,restrict=on,net=10.0.4.0/24",
        "-nic", "user,restrict=on,net=10.0.5.0/24",
    ], cwd=work, stdin=subprocess.DEVNULL)


def ready(work, address, port):
    uart = work / "uart0"
    if not uart.exists() or b"Starting lighttpd" not in uart.read_bytes():
        return False
    # Probe only this fresh VM. Its own CA is generated during first boot.
    web = HTTPSConnection(address, port, timeout=5,
                          context=ssl._create_unverified_context())
    try:
        web.request("GET", "/")
        page = web.getresponse()
        if page.status != 200 or not page.read():
            return False
        web.request("GET", "/redfish/v1/")
        root = web.getresponse()
        if root.status != 200:
            return False
        info = json.loads(root.read())
        if info.get("Product") != "AMI Redfish Server":
            return False
        print("PASS ASUS HTTPS and AMI Redfish", info["RedfishVersion"],
              flush=True)
        return True
    except (OSError, HTTPException, ValueError):
        return False
    finally:
        web.close()


def isolated_address():
    # The factory HTTPS certificate names the BMC's USB network address.
    # Only assign it to loopback in a fresh, unprivileged network namespace.
    address = "169.254.0.17"
    uid, gid = os.getuid(), os.getgid()
    os.unshare(os.CLONE_NEWUSER | os.CLONE_NEWNET)
    Path("/proc/self/uid_map").write_text(f"0 {uid} 1")
    Path("/proc/self/setgroups").write_text("deny")
    Path("/proc/self/gid_map").write_text(f"0 {gid} 1")
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    # SLIRP must see a loopback source. The guest owns 169.254.0.17 itself.
    subprocess.run(["ip", "route", "add", "local", address + "/32", "dev",
                    "lo", "src", "127.0.0.1", "table", "local"], check=True)
    return address


def provision(work, address, port):
    # First-login setup for the pinned, factory-fresh snapshot only.
    ca = work / "chain.pem"
    web = HTTPSConnection(address, port, timeout=15,
                          context=ssl._create_unverified_context())
    try:
        web.connect()
        ca.write_text("".join(ssl.DER_cert_to_PEM_cert(der)
                              for der in web.sock.get_unverified_chain()))
    finally:
        web.close()
    # Use OpenSSL's normal hostname and chain verification as in Qt.
    # AMI's leaf lacks the authority key ID required by Python's strict mode.
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.load_verify_locations(cafile=ca)
    web = HTTPSConnection(address, port, timeout=15, context=context)
    try:
        headers = {"Content-Type": "application/x-www-form-urlencoded"}
        web.request("POST", "/api/session",
                    urlencode(dict(username="admin", password="admin")), headers)
        login = web.getresponse()
        session = json.loads(login.read())
        if login.status != 200 or session.get("passwordStatus") != 1:
            raise RuntimeError("Expected first-login setup on the ASUS snapshot")
        cookies = SimpleCookie()
        for value in login.headers.get_all("Set-Cookie", []):
            cookies.load(value)
        headers["Cookie"] = cookies["QSESSIONID"].OutputString(attrs=[])
        headers["X-CSRFTOKEN"] = session["CSRFToken"]
        password = "Qb7!" + secrets.token_hex(6)
        web.request("POST", "/api/updatenew_password",
                    urlencode(dict(username="admin", password=password)), headers)
        change = web.getresponse()
        if change.status != 200 or json.loads(change.read()).get("code") != 0:
            raise RuntimeError("Snapshot password setup failed")
        return ca, json.dumps(dict(username="admin", password=password)) + "\n"
    finally:
        web.close()


def check_video(args, work, address, source):
    ca, auth = provision(work, address, args.port)

    def capture():
        result = subprocess.run([
            args.hardware_check.resolve(), "--host", address, "--web-port",
            str(args.port), "--ca-file", ca, "--expect-protocol", "megarac",
            "--expect-size", "640x480", "--frame-hashes",
        ], text=True, input=auth, stdout=subprocess.PIPE, timeout=100)
        print(result.stdout.strip(), flush=True)
        result.check_returncode()
        return json.loads(result.stdout)["refreshedSha256"]

    if not args.guest:
        capture()
        return
    with ExitStack() as stack:
        host = stack.enter_context(running(subprocess.Popen([
            args.binaries.resolve() / "qemu-system-x86_64", "-M", "pc",
            "-accel", "tcg", "-m", "64", "-display", "none", "-nic", "none",
            "-vga", "none", "-device", "ast2600-vga,vgamem_mb=8",
            "-drive", "file=boot.img,if=ide,format=raw,snapshot=on",
            "-device", "ipmi-bmc-sim,id=bmc",
            "-device", "isa-ipmi-kcs,bmc=bmc,ioport=0xca2",
            "-qmp", "unix:host.qmp,server=on,wait=off",
        ], cwd=work, stdin=subprocess.DEVNULL)))
        stream = connect(stack, host, work / "host.qmp")

        def screen(rgb):
            publish(stream, work, source)
            return source.read_bytes() == rgb * (640 * 480)

        wait_until(host, lambda: screen(b"\0\xff\0"), 30, "green host VGA")
        green = capture()
        command(stream, "send-key", keys=[{"type": "qcode", "data": "spc"}])
        wait_until(host, lambda: screen(b"\0\0\xff"), 10, "blue host VGA")
        if capture() == green:
            raise RuntimeError("MegaRAC video did not follow the host VGA change")
        print("PASS ASUS MegaRAC followed the green to blue host VGA change")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("archive", type=Path, help="Z890-W880-ASUS-2.2.7.zip")
    parser.add_argument("--port", type=int, default=39443)
    video = parser.add_mutually_exclusive_group()
    video.add_argument("--source", type=Path, help="640x480 RGB24 file")
    video.add_argument("--guest", type=Path, metavar="ASM",
                       help="Test both screens of QATENtion's qemu_guest.asm")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true",
                      help="Exit after HTTPS and Redfish respond")
    mode.add_argument("--hardware-check", type=Path, metavar="PROGRAM",
                      help="Run qatention-hardware-check in a network namespace")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("invalid HTTPS port")
    if args.guest and not args.hardware_check:
        parser.error("--guest requires --hardware-check")
    if args.hardware_check and not hasattr(ssl.SSLSocket, "get_unverified_chain"):
        parser.error("--hardware-check requires Python 3.13 or newer")
    address = isolated_address() if args.hardware_check else "127.0.0.1"
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        prepare(args.archive, work / "flash.bin")
        if args.guest:
            subprocess.run(["nasm", "-f", "bin", "-o", work / "boot.img",
                            args.guest], check=True)
        source = args.source.absolute() if args.source else None
        if args.hardware_check and not source:
            source = work / "frame.rgb"
            source.write_bytes(bytes(640 * 480 * 3))
        with running(launch(args.binaries.resolve(), work, address,
                            args.port, source)) as vm:
            with ExitStack() as stack:
                stream = connect(stack, vm, work / "bmc.qmp")
                enable_dhcp(stream)
                command(stream, "cont")
            print(f"Booting ASUS, private log at {work}/uart0", flush=True)
            wait_until(vm, lambda: ready(work, address, args.port), 360,
                       "ASUS HTTPS and Redfish")
            if args.hardware_check:
                check_video(args, work, address, source)
            elif not args.check:
                print(f"https://{address}:{args.port}/ (Ctrl-C to stop)", flush=True)
                raise SystemExit(vm.wait())


if __name__ == "__main__":
    main()
