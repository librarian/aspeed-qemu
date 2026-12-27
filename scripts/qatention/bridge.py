#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Publish the x86 guest's visible display as atomic 640x480 RGB frames."""

import argparse
import json
import os
from pathlib import Path
import socket
import tempfile
import time


def command(stream, name, **args):
    stream.write(json.dumps({"execute": name, "arguments": args}).encode() + b"\n")
    stream.flush()
    while True:
        reply = json.loads(stream.readline())
        if "error" in reply:
            raise RuntimeError(reply["error"])
        if "return" in reply:
            return reply["return"]


def scale(ppm):
    magic, dims, maxval, rgb = ppm.split(b"\n", 3)
    w, h = map(int, dims.split())
    if (magic != b"P6" or maxval != b"255" or min(w, h) <= 0
            or len(rgb) != w * h * 3):
        raise ValueError("Invalid QEMU screendump")
    columns = [3 * (x * w // 640) for x in range(640)]
    rows = []
    for y in range(480):
        offset = (y * h // 480) * w * 3
        row = rgb[offset:offset + 3 * w]
        if w != 640:
            row = b"".join(row[x:x + 3] for x in columns)
        rows.append(row)
    return b"".join(rows)


def publish(stream, work, output):
    capture = work / "screen.ppm"
    command(stream, "screendump", filename=str(capture))
    raw = work / "pending.rgb"
    raw.write_bytes(scale(capture.read_bytes()))
    raw.replace(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qmp", help="host VM Unix QMP socket")
    parser.add_argument("output", type=Path, help="private path for video-source")
    args = parser.parse_args()
    os.umask(0o077)
    with tempfile.TemporaryDirectory(dir=args.output.absolute().parent) as tmp:
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(10)
            sock.connect(args.qmp)
            with sock.makefile("rwb") as stream:
                if "QMP" not in json.loads(stream.readline()):
                    raise RuntimeError("Missing QMP greeting")
                command(stream, "qmp_capabilities")
                while True:
                    publish(stream, Path(tmp), args.output)
                    time.sleep(0.1)


if __name__ == "__main__":
    main()
