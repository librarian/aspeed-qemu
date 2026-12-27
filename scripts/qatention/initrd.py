# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a diskless x86 Linux test guest from installed kernel modules."""

from pathlib import Path
import shutil
import subprocess


def initramfs(work, busybox, release, drivers, script):
    root = work / "root"
    for name in ("bin", "dev", "proc", "sys", "media"):
        (root / name).mkdir(parents=True)
    shutil.copy(busybox, root / "bin/busybox")
    (root / "bin/sh").symlink_to("busybox")
    modules = []
    version = ["--set-version", release] if release else []
    for driver in drivers:
        deps = subprocess.check_output([
            "modprobe", *version, "--show-depends", driver
        ], text=True)
        for line in deps.splitlines():
            if not line.startswith("insmod "):
                continue
            path = Path(line.split()[1])
            name = path.name.split(".ko")[0] + ".ko"
            if name in modules:
                continue
            modules.append(name)
            if path.suffix == ".ko":
                shutil.copy(path, root / name)
            else:
                unpack = {".xz": "xz", ".zst": "zstd", ".gz": "gzip"}
                with (root / name).open("wb") as target:
                    subprocess.run([unpack[path.suffix], "-dc", path],
                                   stdout=target, check=True)
    init = root / "init"
    init.write_text("""#!/bin/sh
set -e
/bin/busybox --install -s /bin
export PATH=/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
""" + "".join(f"insmod /{m}\n" for m in modules) + script)
    init.chmod(0o755)
    files = "".join(str(p.relative_to(root)) + "\n" for p in root.rglob("*"))
    with (work / "initrd").open("wb") as output:
        subprocess.run(["cpio", "-o", "-H", "newc"], input=files, text=True,
                       cwd=root, stdout=output, check=True)
