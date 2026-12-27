#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Firmware-free checks for the QATENtion QEMU device profiles."""

from contextlib import contextmanager
from pathlib import Path
import subprocess
import sys
import tempfile

from bridge import scale


@contextmanager
def qtest(binary, *args):
    with subprocess.Popen([binary, "-accel", "qtest", "-display", "none",
                           "-nodefaults", "-qtest", "stdio", "-qtest-log",
                           "/dev/null", *args], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as vm:
        def execute(cmd):
            print(cmd, file=vm.stdin, flush=True)
            result = vm.stdout.readline().strip().split()
            assert result and result[0] == "OK", (cmd, result)
            if len(result) > 1:
                return int(result[1], 0)
        try:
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


def main():
    build = Path(sys.argv[1]).resolve()
    for model, rev in (("ast2400", 0x30), ("ast2600", 0x52), ("ast2700", 0x72)):
        pci(build / "qemu-system-x86_64", model, rev)
    rgb = scale(b"P6\n2 1\n255\n" + bytes.fromhex("ff00000000ff"))
    assert rgb == (b"\xff\0\0" * 320 + b"\0\0\xff" * 320) * 480


if __name__ == "__main__":
    main()
