# QATENtion QEMU lab

This branch is a Linux x86-64 test fork. The first six changes are
[Jamin Lin's v2 series](https://patchew.org/QEMU/20260910014447.4110781-1-jamin._5Flin%40aspeedtech.com/).
The AST2400 PCI variant and the Supermicro video path are separate local
experiments. Keep the patch series separate when rebasing. Once QEMU ships
equivalent host and BMC devices, rerun these tests before retiring the fork.

## Build and check

From the repository root on Ubuntu 24.04, install the packages listed in
`.github/workflows/qatention.yml`. Python 3, Git and network access to the
QEMU build dependencies are needed for a fresh checkout.

```sh
JOBS=4 scripts/qatention/build.sh build
python3 scripts/qatention/test.py build
```

The GitHub Actions artifact contains the two Linux binaries in `bin`,
ROMs in `share/qemu` and the scripts in `qatention`. Keep that layout.
Run `python3 qatention/test.py bin` after extraction. The binaries are
dynamically linked. The Ubuntu runtime needs GLib, Pixman, libfdt, libslirp,
libseccomp and zlib. Use `ldd` to check the local libraries.

The profiles select x86 pc/q35, legacy IDE, VGA, simulated IPMI KCS,
ASPEED PCI VGA and ARM ASPEED boards. ARM uses TCG. The x86 host can use
either TCG or KVM. The GitHub workflow runs without KVM or private inputs.
The device checks cover all three VGA variants, the stock BMC stub,
mode detection, interrupts, DMA limits and changing compressed frames.

## Check the real Supermicro iKVM path

Use only in a trusted, disposable lab. Use the vendor image for the
[X10SDV-6C+-TLN4F](https://www.supermicro.com/en/support/resources/downloadcenter/firmware/MBD-X10SDV-6C%2B-TLN4F/BMC).
Extract `BMC_X10AST2400-C001MS_20260529_04.07_STD.bin` from the 4.07
package locally. The launcher checks its SHA-256 and supplies two synthetic
MAC addresses in the U-Boot environment of a temporary copy. QEMU writes to
a snapshot. The vendor firmware, keys and credentials are never bundled.

Set `IMAGE` to that raw file and `QA` to a QATENtion checkout with
`build/qatention-capture` and `tests/qemu_guest.asm` (tested at 6e85d6c).
Install NASM. From the fork root run the following in Bash with both
loopback ports 38443 and 5900 free. For the extracted kit replace
`scripts/qatention` with `qatention` and `build` with `bin`.

```bash
read -rs -p 'Disposable guest password: ' guest_password
printf '\n'
printf '%s\n' "$guest_password" | python3 scripts/qatention/live.py build "$IMAGE" "$QA" --accel kvm
unset guest_password
```

Omit `--accel kvm` for TCG. The password is for the isolated guest's
factory ADMIN account only. The test accepts the guest's self-signed TLS
certificate. It binds HTTPS and iKVM only on IPv4 loopback, uses restricted
user networking, and removes guest files and logs on normal exit.

The x86 boot sector verifies its local simulated IPMI controller and turns
green. The test reads the AST2400 screen through QMP, boots the BMC, and
checks the decoded green image. It sends Space through host QMP and checks
blue using a second console connection. The actual firmware handles web
login, console negotiation, TLS, and the ASPEED stream. The x86 IPMI
simulator is independent of the ARM guest.

## Use another host

From a private directory on the same machine, set `BIN` and `TOOLS` to
the absolute paths of the binaries and these scripts. Use three terminals
with the same directory and variables. The first command deliberately
shows SeaBIOS without a boot disk. Add a trusted IDE image if needed.

```sh
"$BIN/qemu-system-x86_64" -M pc -accel tcg -m 256 -display none -nic none \
  -vga none -device ast2400-vga,vgamem_mb=8 -qmp unix:host.qmp,server=on,wait=off
```

```sh
python3 "$TOOLS/bridge.py" host.qmp frame.rgb
```

Once `frame.rgb` exists, start the BMC. Wait for the guest to finish booting.

```sh
python3 "$TOOLS/x10.py" "$BIN" "$IMAGE" frame.rgb
```

Connect QATENtion to 127.0.0.1 with HTTPS port 38443 and console port
5900. Stop each process with Ctrl+C. Screen captures and QMP sockets are
sensitive. Keep the directory private and remove the last frame afterwards.

## Model boundaries

* The bridge takes QMP PPM snapshots, scales to 640x480 and publishes
  atomic RGB24 frames about ten times per second. It captures the visible
  console, including BIOS text. It retains the last frame if stopped.
* Only `supermicrox11-bmc,video-source=PATH -m 128M` enables the video
  registers at 0x1e700000, IRQ 7 and experimental high DRAM alias in
  the low 64 MiB to 128 MiB window. Migration is blocked in this mode.
  The default machine remains unchanged.
* The encoder emits full ASPEED DCT frames with approximate quantization,
  luma detail and averaged chroma. It omits hardware scaling, differential
  updates, HQ refinement, standard JPEG mode and precise hardware timing.
  Other firmware, resolutions and SoCs have not been validated.
* This is a one-way video connection. Remote keyboard, mouse, virtual
  media, power, sensors and host IPMI are not wired between the VMs.
  QMP injects the test key. Keep testing those features on hardware.
