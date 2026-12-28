#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Firmware-free checks for the QATENtion QEMU device profiles."""

from contextlib import contextmanager, ExitStack
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

from asus import enable_dhcp
from asus_io import AsusButtons, PORTS
from bridge import command, qmp_session, scale
from power import BUTTON, RESET, Buttons, computer, connect, power_link
from supermicro import IMAGES, SupermicroButtons, prepare
from x10 import export_ports, usb_devices


@contextmanager
def qtest(binary, *args, pass_fds=(), qmp=None, irqs=None):
    if qmp:
        args += ("-qmp", f"unix:{qmp},server=on,wait=off")
    with subprocess.Popen([binary, "-accel", "qtest", "-display", "none",
                           "-nodefaults", "-qtest", "stdio", "-qtest-log",
                           "/dev/null", *args], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True,
                          pass_fds=pass_fds) as vm:
        def execute(cmd):
            print(cmd, file=vm.stdin, flush=True)
            result = vm.stdout.readline().strip().split()
            while irqs is not None and result and result[0] == "IRQ":
                irqs.append((result[1], int(result[2])))
                result = vm.stdout.readline().strip().split()
            assert result and result[0] == "OK", (cmd, result)
            if len(result) > 1:
                return int(result[1], 0)
        try:
            with ExitStack() as stack:
                if qmp:
                    yield execute, connect(stack, vm, qmp)
                else:
                    yield execute
        finally:
            vm.terminate()
            vm.wait(timeout=5)


def pci(binary, model, revision):
    with qtest(binary, "-M", "pc", "-device",
               f"{model}-vga,addr=4,vgamem_mb=8") as cmd:
        def config(offset, write=None):
            cmd(f"outl 0xcf8 {0x80002000 + offset:#x}")
            if write is not None:
                cmd(f"outl 0xcfc {write:#x}")
            return cmd("inl 0xcfc")

        assert config(0) == 0x20001a03
        assert config(8) & 255 == revision
        assert config(0x10, 0xffffffff) & 0xfffffff0 == 0xff800000
        config(0x10, 0xe0000000)
        config(0x14, 0xf0000000)
        if model == "ast2400":
            assert config(0x18, 0xffffffff) & 0xffff == 0xff81
            config(0x18, 0xc001)
        else:
            assert config(0x18, 0xffffffff) == 0
        config(4, 3)
        cmd("writeb 0xf00003d4 0x80")
        assert cmd("readb 0xf00003d5") == 0xa8
        cmd("writel 0xe0000000 0x11223344")
        assert cmd("readl 0xe0000000") == 0x11223344
        if model == "ast2400":
            cmd("outw 0xc054 0x42af")
            assert cmd("readb 0xf00003d5") == 0x42
            cmd("writew 0xf00003d4 0x37af")
            assert cmd("inb 0xc055") == 0x37
    print("PASS", model, "PCI and register access")


def asus(binary, work):
    with qtest(binary, "-M", "ast2600-evb", "-nic", "none",
               qmp=work / "asus.qmp") as (cmd, stream):
        assert cmd("readl 0x1e780800") & (1 << 28) == 0
        enable_dhcp(stream)
        assert cmd("readl 0x1e780800") & (1 << 28)
        assert cmd("readl 0x1e70035c") == 0  # stock EVB

    source = work / "asus.rgb"
    source.write_bytes(b"\0\xff\0" * (640 * 480))
    irqs = []
    with qtest(binary, "-M", f"ast2600-evb,video-source={source}",
               "-nic", "none", irqs=irqs) as cmd:
        cmd("irq_intercept_in /machine/soc/a7mpcore")
        cmd("writel 0x1e700304 0x1b")
        cmd("writel 0x1e700004 1")
        cmd("clock_step 2000000")
        assert cmd("readl 0x1e700308") == 16
        cmd("writel 0x1e700308 16")
        assert irqs == [("raise", 7), ("lower", 7)], irqs
        # AMI uses physical addresses and does not program VE_MEM_START/END.
        cmd("writel 0x1e700030 0x028001e0")
        cmd("writel 0x1e700034 0x028001e0")
        cmd("writel 0x1e700058 0x1f")
        cmd("writel 0x1e700060 0x3dc92502")

        def capture(address, mode=0):
            cmd(f"writel 0x1e700054 {address:#x}")
            cmd(f"writel 0x1e700004 {0x500a1 | mode:#x}")
            cmd(f"writel 0x1e700004 {0x500b3 | mode:#x}")
            cmd("clock_step 40000000")
            assert cmd("readl 0x1e700308") == 10
            cmd("writel 0x1e700308 10")
            return cmd("readl 0x1e700070")

        assert capture(0xb2384000)
        green = cmd("read 0xb2384000 32")
        source.write_bytes(b"\0\0\xff" * (640 * 480))
        assert capture(0xb2384000)
        assert green and green != cmd("read 0xb2384000 32")
        for invalid in [0x32384000, 0x7ffffffc, 0xbffffffc, 0xfffffffc]:
            assert not capture(invalid)
        # X14 requests baseline JPEG and reads a byte count at VE+0x84.
        assert capture(0xb2384000, 1 << 13)
        size = cmd("readl 0x1e700084")
        assert 100 < size <= 1024 * 1024
        assert cmd("readw 0xb2384000") == 0xd8ff
        assert cmd(f"readw {0xb2384000 + size - 2:#x}") == 0xd9ff
        assert not capture(0xbffffffc, 1 << 13)
        assert not cmd("readl 0x1e700084")
    print("PASS AST2600 JPEG capture, size and DMA limits")
    print("PASS AST2600 DHCP jumper, IRQ, capture, frame change and DMA limits")


def video(binary, work):
    source = work / "frame.rgb"
    source.write_bytes(b"\0\xff\0" * (640 * 480))
    machine = "supermicrox11-bmc"
    options = ["-m", "128M", "-nic", "none"]
    with qtest(binary, "-M", machine, *options) as cmd:
        assert cmd("readl 0x1e70035c") == 0  # stock stub
    machine += f",video-source={source}"
    with qtest(binary, "-M", machine, *options) as cmd:
        def read(offset):
            return cmd(f"readl {0x1e700000 + offset:#x}")

        def write(offset, value):
            cmd(f"writel {0x1e700000 + offset:#x} {value:#x}")

        def capture(mode=0x400):
            write(4, mode)
            write(4, mode | 0x32)
            cmd("clock_step 40000000")
            assert read(0x308) == 10
            write(0x308, 10)
            return read(0x70)

        write(0x304, 0x10)
        write(4, 1)
        cmd("clock_step 2000000")
        assert read(0x308) == 16 and cmd("readl 0x1e6c0090") & 128
        write(0x308, 16)
        assert not cmd("readl 0x1e6c0090") & 128
        for offset, size in [(0x90, 640), (0x94, 480)]:
            edge = read(offset)
            assert (edge >> 16) - (edge & 0xffff) + 1 == size
        for offset, value in [(0x310, 0x5900000), (0x314, 0x7000000),
                              (0x30, 0x28001e0), (0x34, 0x28001e0),
                              (0x54, 0x6b00000), (0x58, 0x1f),
                              (0x60, 0x825c3)]:
            write(offset, value)
        words = capture()
        assert 0 < words * 4 == read(0x78)
        assert read(0x74) == 1200 << 16
        green = cmd("read 0x06b00000 32")
        assert green and green == cmd("read 0x46b00000 32")
        source.write_bytes(b"\0\0\xff" * (640 * 480))
        assert capture() and green != cmd("read 0x06b00000 32")
        # A nonuniform tile must also exercise AC Huffman coding.
        source.write_bytes(b"\xff\xff\xff\0\0\0" * (320 * 480))
        assert capture(0) > words and read(0x74) == 4800 << 16
        write(0x58, 0)  # 4 KiB
        assert capture() == 0
        write(0x58, 0x1f)
        for invalid in [0x58ffffc, 0x6fffffc, 0xfffffffc]:
            write(0x54, invalid)
            assert capture() == read(0x74) == read(0x78) == 0
        write(0x54, 0x6b00000)
        source.write_bytes(b"short")
        assert capture() == 0
    print("PASS AST2400 mode, IRQ, capture, frame change and DMA limits")


def ethernet(binary):
    # Reuse a single receive descriptor, leaving the old byte count in place.
    sender, nic = socket.socketpair()
    with sender, nic, qtest(binary, "-M", "supermicrox11-bmc",
                            "-nic", f"socket,fd={nic.fileno()}",
                            pass_fds=(nic.fileno(),)) as cmd:
        cmd("writel 0x40001000 0x40000000")  # End of ring
        cmd("writel 0x4000100c 0x40002000")
        cmd("writel 0x1e660024 0x40001000")
        cmd("writel 0x1e660050 0x400a")  # Receive all frames
        for size in (1514, 60):
            sender.sendall(struct.pack(">I", size) + bytes(size))
            for _ in range(100):
                status = cmd("readl 0x40001000")
                if status & 0x80000000:
                    break
                time.sleep(0.01)
            assert status & 0x80000000
            assert status & 0x3fff == size + 4  # Includes Ethernet CRC
            cmd(f"writel 0x40001000 {status & 0x7fffffff:#x}")
    print("PASS AST2400 recycled Ethernet buffer length")


def power(build, work):
    # A guest exiting during a press must not be restarted on release.
    buttons = Buttons()
    assert buttons.sample(BUTTON, True, 0) is None
    assert buttons.sample(0, True, 1) is None
    assert buttons.sample(BUTTON, False, 5) is None
    assert buttons.sample(0, True, 6) is None
    assert buttons.sample(BUTTON, True, 10) == "acpi"

    host = [build / "qemu-system-x86_64", "-M", "pc", "-accel", "tcg",
            "-display", "none", "-nic", "none", "-vga", "none",
            "-device", "ast2400-vga", "-qmp", "unix:pc.qmp,server=on,wait=off"]
    with qtest(build / "qemu-system-arm", "-M", "supermicrox11-bmc",
               "-nic", "none", qmp=work / "bmc.qmp") as (cmd, gpio):
        cmd("writel 0x1e780024 0x3c")
        cmd("writel 0x1e780020 0x28")
        now = 0
        with power_link(work, gpio, host, lambda: now) as tick:
            def pins(value):
                cmd(f"writel 0x1e780020 {value:#x}")
                pid = tick()
                assert bool(cmd("readl 0x1e780000") & (1 << 16)) == bool(pid)
                return pid

            idle = BUTTON | RESET
            assert pins(RESET) is None
            # A BMC reading the old frame must not see a partial rewrite.
            source = work / "frame.rgb"
            source.write_bytes(b"old")
            with source.open("rb") as reader:
                first = pins(idle)
                assert reader.read() == b"old"
            assert source.stat().st_size == 640 * 480 * 3
            assert first and pins(BUTTON) == first
            assert pins(idle) == first
            assert pins(RESET) == first
            now += 6
            assert pins(idle) is None
            assert pins(RESET) is None
            assert pins(idle)
    print("PASS AST2400 power button, reset, forced off, restart and C0")


def supermicro_board(build, work):
    archive = work / "invalid.zip"
    archive.write_bytes(b"invalid")
    for board in IMAGES:
        try:
            prepare(board, archive, work / "unused.bin")
        except ValueError as error:
            assert "package SHA-256 mismatch" in str(error)
        else:
            raise AssertionError("Unverified firmware accepted")
    with qtest(build / "qemu-system-arm", "-M", "ast2600-evb", "-nic", "none",
               qmp=work / "smci.qmp") as (cmd, gpio):
        buttons = SupermicroButtons()
        cmd("writel 0x1e780024 0xc000000")

        def sample(pins, now):
            cmd(f"writel 0x1e780020 {pins << 24:#x}")
            powered = bool(cmd("readl 0x1e780020") & 4)
            return buttons.sample(buttons.read(gpio), powered, now)

        idle = BUTTON | RESET
        command(gpio, "qom-set", path="/machine/soc/gpio",
                property=buttons.power_good, value=False)
        assert not cmd("readl 0x1e780020") & 4
        assert sample(idle, 0) is None
        assert sample(RESET, 1) is None
        assert sample(idle, 2) == "on"
        command(gpio, "qom-set", path="/machine/soc/gpio",
                property=buttons.power_good, value=True)
        assert cmd("readl 0x1e780020") & 4
        assert sample(BUTTON, 3) == "reset"
        assert sample(idle, 4) is None
        assert sample(RESET, 5) is None
        assert sample(idle, 6) == "acpi"
        assert sample(RESET, 7) is None
        assert sample(idle, 14) == "off"
    print("PASS Supermicro AST2600 standby, power-on, reset and E2 feedback")


def asus_board(build, work):
    devices = export_ports([(work / (name + ".sock"), name, port)
                            for name, port in PORTS.items()])
    host = computer(build, "tcg", [], ports=PORTS, vga="ast2600")
    with qtest(build / "qemu-system-arm", "-M", "ast2600-evb", "-nic", "none",
               *devices, qmp=work / "io.qmp") as (cmd, gpio):
        # V4 and I3 are active-low outputs, V6 is host power good.
        cmd("writel 0x1e78008c 0x1000")
        cmd("writel 0x1e780074 8")
        cmd("writel 0x1e780088 0x1000")
        cmd("writel 0x1e780070 8")
        cmd("writel 0x1e6a0000 1")
        now = 0
        with power_link(work, gpio, host, lambda: now,
                        buttons=AsusButtons()) as tick:
            def press(level):
                cmd(f"writel 0x1e780088 {level}")
                pid = tick()
                assert bool(cmd("readl 0x1e780088") & 0x4000) == bool(pid)
                return pid

            assert not press(0)
            first = press(0x1000)
            assert first
            for _ in range(100):
                cmd("clock_step 1000000")
                if cmd("readl 0x1e6a000c") & 0x40:
                    break
                time.sleep(0.01)
            else:
                raise RuntimeError("Missing AST2600 USB hub reset")
            cmd("writel 0x1e780070 0")
            assert tick() == first
            cmd("writel 0x1e780070 8")
            assert tick() == first
            assert press(0) == first
            now += 1
            assert press(0x1000) == first
            assert press(0) == first
            now += 8
            assert not press(0x1000)
            assert not press(0)
            assert press(0x1000)
    print("PASS AST2600 USB hub, power button, reset, forced off and V6")


def usb(build, work):
    path = work / "hid.sock"
    media = work / "media.sock"
    with qtest(build / "qemu-system-arm", "-M", "supermicrox11-bmc",
               "-nic", "none", *usb_devices(path, media)) as bmc:
        bmc("writel 0x1e6a0000 1")
        assert not bmc("readl 0x1e6a000c") & 0x40
        with qtest(build / "qemu-system-x86_64", "-M", "pc", "-nic", "none",
                   "-device", "qemu-xhci,id=xh",
                   "-chardev", f"socket,id=hid,path={path}",
                   "-device", "usb-redir,chardev=hid,bus=xh.0",
                   "-chardev", f"socket,id=cdrom,path={media}",
                   "-device", "usb-redir,chardev=cdrom,bus=xh.0") as host:
            # The export controller resets the hub after the usbredir hello.
            for _ in range(100):
                host("clock_step 1000000")
                bmc("clock_step 1000000")
                if bmc("readl 0x1e6a000c") & 0x40:
                    break
                time.sleep(0.01)
            else:
                raise RuntimeError("Missing USB bus reset after host attach")
    print("PASS x86 xHCI to AST2400 USB hub reset over usbredir")


def qmp_shutdown():
    client, server = socket.socketpair()
    with client, server:
        server.sendall(b'{"QMP":{}}\n{"return":{}}\n')
        with qmp_session(client) as stream:
            assert b"qmp_capabilities" in server.recv(1024)
            server.close()
            try:
                command(stream, "screendump")
            except BrokenPipeError:
                pass  # The power loop handles the failed command once.
            else:
                raise AssertionError("Expected a closed QMP socket")
    print("PASS QMP disconnect during screendump and clean shutdown")


def main():
    qmp_shutdown()
    build = Path(sys.argv[1]).resolve()
    for model, rev in (("ast2400", 0x30), ("ast2600", 0x52), ("ast2700", 0x72)):
        pci(build / "qemu-system-x86_64", model, rev)
    with tempfile.TemporaryDirectory() as work:
        asus(build / "qemu-system-arm", Path(work))
        ethernet(build / "qemu-system-arm")
        video(build / "qemu-system-arm", Path(work))
        usb(build, Path(work))
        power(build, Path(work))
        asus_board(build, Path(work))
        supermicro_board(build, Path(work))
    rgb = scale(b"P6\n2 1\n255\n" + bytes.fromhex("ff00000000ff"))
    assert rgb == (b"\xff\0\0" * 320 + b"\0\0\xff" * 320) * 480


if __name__ == "__main__":
    main()
