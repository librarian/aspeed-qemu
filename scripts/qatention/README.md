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
The ring tests cover 32-entry and 256-entry descriptor wraparound, bulk
OUT buffers posted before DMA starts, and a transfer paused between two
descriptors. The Ethernet test reuses a receive descriptor for a shorter
packet, which previously gave the firmware an incorrect frame length.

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

## Verify USB virtual media

The X10 firmware exposes its virtual CD-ROM on downstream port 1.2.
The test builds a fresh ISO containing 256 KiB of random data and boots
a diskless Linux PC with both USB exports connected. Only QATENtion is
given the ISO. Linux must mount the CD read-only and report the correct
SHA-256 over serial. The test stops the media client and waits for the
drive to disappear. It uses a blank video source and needs no root access.

Use the same IMAGE and QA as above. Free loopback TCP ports 38443, 5900
and 38623. Install xorriso, cpio, kmod, static BusyBox and the decompressor
for the installed kernel modules (xz, zstd or gzip). Use a readable x86-64
kernel with devtmpfs, xHCI, USB storage, SCSI CD-ROM and ISO 9660 support.
For a different installed kernel, supply its module version with
`--release`. Omit `--accel kvm` for TCG.

```bash
read -rs -p 'Disposable guest password: ' guest_password
printf '\n'
printf '%s\n' "$guest_password" | python3 scripts/qatention/media.py \
  build "$IMAGE" "$QA/build/qatention-capture" \
  --kernel "/boot/vmlinuz-$(uname -r)" --busybox /bin/busybox --accel kvm
unset guest_password
```

For an interactive Linux PC, add these arguments to the x86 command above
and append `--media cdrom.sock` to the BMC command. Use the same private
directory for both sockets.
For media alone, omit the HID chardev, its usb-redir device and
`--usb hid.sock`. Keep the xHCI controller.

```sh
-chardev socket,id=cdrom,path=cdrom.sock,reconnect-ms=500 \
-device usb-redir,chardev=cdrom,bus=xh.0
```

The launcher forwards loopback TCP 38623 to the BMC's media service on
TCP 623 only when media is enabled. In a separate terminal, run the
following and enter the disposable guest password when prompted.

```sh
"$QA/build/qatention-capture" --host 127.0.0.1 --web-port 38443 \
  --user ADMIN --vmedia-port 38623 --mount-iso "$ISO" --timeout 600
```

Look for USB ID `0ea0:1111` and an IPMI Virtual CDROM in the guest.
Unmount the filesystem inside Linux before stopping the client with Ctrl+C.

## Control host power from QATENtion

Use a bootable raw x86 disk and the same X10 firmware as above. This
launcher starts the BMC, connects its GPIO pins to the PC, and handles
video and USB in one process. Stop other lab instances first. The PC
begins off. **Every power-on starts a fresh disk snapshot.** A reset
preserves the current snapshot, while both shutdown modes discard it.

```sh
python3 scripts/qatention/power.py build "$IMAGE" "$DISK" --accel kvm --media
```

Omit `--media` to leave the virtual CD and loopback port 38623 disabled.
Wait for `Host off`, connect QATENtion to 127.0.0.1 on HTTPS port 38443
and console port 5900, and choose Power on. Reset reboots the running
PC. Soft off sends the ACPI power button to the guest OS, which must
handle it. Power off stops the PC even if the OS is unresponsive.
The BMC remains running between boots. Ctrl+C stops both VMs.

The bridge polls the X10 4.07 firmware's active-low E2 power and E3 reset
signals using private QMP sockets. E2 starts low on this image. Its first
release starts the PC. While running, a short press requests ACPI shutdown
and a long press forces power off. We measured about four and six seconds
respectively and use a five-second threshold at release. Pausing the BMC
or severe scheduling delays can distort these timings. GPIO C0 reports
power good from the PC's process lifetime, independently of OS readiness.
The bridge blanks the video source when power is lost.

### Run the end-to-end power test

Build the helper as for the keyboard test. Use a matching Linux kernel,
static BusyBox, kmod, cpio and module decompressor as for the media test.
The kernel needs ACPI button and evdev support. The test opens both USB
exports, so all three loopback ports must be free.

```bash
cmake -S scripts/qatention/usb-key -B build-key -DQATENTION_SOURCE="$QA"
cmake --build build-key --target power-client -j4
read -rs -p 'Disposable guest password: ' guest_password
printf '\n'
printf '%s\n' "$guest_password" | python3 scripts/qatention/power-test.py \
  build "$IMAGE" build-key/power-client --kernel "/boot/vmlinuz-$(uname -r)" \
  --busybox /bin/busybox --accel kvm
unset guest_password
```

The client uses QATENtion's iKVM commands and checks returned power status.
A diskless Linux guest reports each boot and records the ACPI event over
serial. Reset must keep the same VM process. After soft and forced off,
the test starts the PC again. Omit `--accel kvm` for TCG. The firmware-free
test in CI drives the AST2400 GPIO registers directly with a TCG PC.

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
  socket and x86 xHCI controller. Virtual media uses a second USB socket.
  The media test covers read-only ISO access. Writable storage, sensors
  and a shared host IPMI controller remain outside these tests.
  The firmware-free CI tests do not boot vendor firmware.
