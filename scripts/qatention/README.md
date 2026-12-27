# QATENtion QEMU lab

This branch is a Linux x86-64 test fork. The first six changes are
[Jamin Lin's v2 series](https://patchew.org/QEMU/20260910014447.4110781-1-jamin._5Flin%40aspeedtech.com/).
The USB model builds on the
[sineferro USB patches](https://github.com/sineferro/qemu-build/tree/e5665d6a2b97554b070da6b5530803bf27b43951/patches).
The AST2400 PCI variant, USB controller integration and Supermicro video
path are local experiments. Keep the patch series separate when rebasing.
Once QEMU ships equivalent host and BMC devices, rerun these tests before
retiring the fork.

## Build and check

From the repository root on Ubuntu 24.04, install the packages listed in
`.github/workflows/qatention.yml`. Python 3, Git and network access to the
QEMU build dependencies are needed for a fresh checkout.

```sh
JOBS=4 scripts/qatention/build.sh build
python3 scripts/qatention/test.py build
scripts/qatention/test-usb.sh build
```

The GitHub Actions artifact contains the two Linux binaries in `bin`,
ROMs in `share/qemu` and the scripts in `qatention`. Keep that layout.
Run `python3 qatention/test.py bin` after extraction. The binaries are
dynamically linked. The Ubuntu runtime needs GLib, Pixman, libfdt, libslirp,
libseccomp, libusbredirparser and zlib. Use `ldd` to check the local libraries.

The profiles select x86 pc/q35, legacy IDE, VGA, simulated IPMI KCS,
ASPEED PCI VGA and ARM ASPEED boards. ARM uses TCG. The x86 host can use
either TCG or KVM. The GitHub workflow runs without KVM or private inputs.
The device checks cover all three VGA variants, the stock BMC stub,
mode detection, interrupts, DMA limits and changing compressed frames.
The USB tests build from source and exercise the virtual hub, USB export
and USB networking. The AST2400 regression uses the guest EHCI controller
to request an 18-byte descriptor from an eight-byte control endpoint.
The ring test covers both 32-entry and 256-entry descriptor wraparound.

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

## Verify keyboard input through iKVM

For a complete keyboard round trip, build the small helper against a local
QATENtion source tree with its usual Qt, NSS and spdlog dependencies. Use
an absolute path for `QA`. The helper connects only to the loopback guest
and reads the disposable ADMIN password from stdin. It verifies the green
frame, presses and releases Space through QATENtion, and verifies the blue
frame in the same console session.

```bash
cmake -S scripts/qatention/usb-key -B build-key -DQATENTION_SOURCE="$QA"
cmake --build build-key --target usb-key -j4
read -rs -p 'Disposable guest password: ' guest_password
printf '\n'
printf '%s\n' "$guest_password" | python3 scripts/qatention/live.py \
  build "$IMAGE" "$QA" --usb-key build-key/usb-key --accel kvm
unset guest_password
```

The test boots the BMC first, gives SeaBIOS two seconds to detect USB
devices and checks the redirected device's attachment. QEMU warns about
the `etc/` prefix because SeaBIOS expects `etc/usb-time-sigatt` there.
This mode never sends a QMP key. The default test without `--usb-key`
uses QMP for a video check.

For the TCG boot-sector test with USB, the script sets `pc,smm=off`.
With SMM enabled the test PC stalled in System Management Mode while
polling the boot keyboard. The KVM test and normal QEMU machine defaults
are unchanged.

## Use another host with USB input

From a private directory (mode 0700) on the same machine, set `BIN` and `TOOLS` to
the absolute paths of the binaries and these scripts. Use three terminals
with the same directory and variables. Set DISK to a trusted bootable
raw Linux image with xHCI and USB HID support. The disposable host uses
a snapshot. Its USB client retries while the BMC starts. A missing socket
message is expected before the BMC creates `hid.sock`.

```sh
"$BIN/qemu-system-x86_64" -M pc -accel tcg -m 1024 -display none -nic none \
  -drive "file=$DISK,if=ide,format=raw,snapshot=on" \
  -device qemu-xhci,id=xh \
  -chardev socket,id=hid,path=hid.sock,reconnect-ms=500 \
  -device usb-redir,chardev=hid,bus=xh.0 \
  -vga none -device ast2400-vga,vgamem_mb=8 -qmp unix:host.qmp,server=on,wait=off
```

```sh
python3 "$TOOLS/bridge.py" host.qmp frame.rgb
```

Once `frame.rgb` exists, start the BMC. Wait for the guest to finish booting.

```sh
python3 "$TOOLS/x10.py" "$BIN" "$IMAGE" frame.rgb --usb hid.sock
```

Connect QATENtion to 127.0.0.1 with HTTPS port 38443 and console port
5900. The BMC exports its first downstream port (1.1) as one composite
ATEN keyboard and mouse. Linux should show USB ID `0557:2419` and two HID
interfaces. The firmware may reconnect them when it switches mouse modes.
After boot, run `evtest` inside the x86 guest on each HID event device.
Press and release A, then move and click in QATENtion. Check for KEY_A,
ABS_X, ABS_Y and BTN_LEFT events, including both key and button releases.

Only the two VMs use the USB socket. No physical USB device is needed.
Keep the directory private. Anyone with socket access could observe input
or control a VM. Stop the processes with Ctrl+C and remove the last frame
and any stale sockets. For video alone omit the three xHCI/usbredir options
and `--usb hid.sock`.

## Model boundaries

* The bridge takes QMP PPM snapshots, scales to 640x480 and publishes
  atomic RGB24 frames about ten times per second. It captures the visible
  console, including BIOS text. It retains the last frame if stopped.
* Only `supermicrox11-bmc,video-source=PATH -m 128M` enables the video
  registers at 0x1e700000, IRQ 7 and experimental high DRAM alias in
  the low 64 MiB to 128 MiB window. Migration is blocked in this mode.
  Those video extensions remain off by default.
* The encoder emits full ASPEED DCT frames with approximate quantization,
  luma detail and averaged chroma. It omits hardware scaling, differential
  updates, HQ refinement, standard JPEG mode and precise hardware timing.
  Other firmware, resolutions and SoCs have not been validated.
* USB input travels through the firmware, AST2400 virtual hub, usbredir
  socket and x86 xHCI controller. The launcher exports only the HID port.
  Virtual media, power control, sensors and host IPMI remain separate.
  The firmware-free CI tests do not boot vendor firmware.
