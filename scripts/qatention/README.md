# QATENtion QEMU lab

This branch is a Linux x86-64 test fork. The first six changes are
[Jamin Lin's v2 series](https://patchew.org/QEMU/20260910014447.4110781-1-jamin._5Flin%40aspeedtech.com/).
The USB model builds on the
[sineferro USB patches](https://github.com/sineferro/qemu-build/tree/e5665d6a2b97554b070da6b5530803bf27b43951/patches).
The AST2400 PCI variant, USB controller integration and the Supermicro and
ASUS video paths are local experiments. Keep the patch series separate when rebasing.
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

## Boot ASUS MegaRAC on the AST2600 EVB

Use the [ASUS Pro WS W880-ACE SE BMC 2.2.7 package](https://www.asus.com/motherboards-components/motherboards/workstation/pro-ws-w880-ace-se/helpdesk_bios?model2Name=Pro-WS-W880-ACE-SE)
in a trusted, disposable Linux lab. Keep the original ZIP private. The
launcher verifies the published SHA-256, copies the 64 MiB SPI flash portion
of the update into a private directory and boots a writable snapshot. It
runs no vendor update utilities. The guest uses TCG, 1 GiB RAM and restricted
user networking. QMP sets GPIO 18D4 high before the first instruction to
keep the DHCP lease. A low pin forces the guest address to 10.10.10.10.

From the fork root, set `ASUS` to the downloaded ZIP. For the extracted kit
replace `scripts/qatention` with `qatention` and `build` with `bin`.

```sh
ASUS=/path/to/Z890-W880-ASUS-2.2.7.zip
python3 scripts/qatention/asus.py build "$ASUS" --check
```

Allow several minutes for first boot. This checks the HTTPS homepage and
AMI Redfish service root. Omit `--check` to stay up on
`https://127.0.0.1:39443/` until Ctrl-C. Set `--port` to change the local
port. Expect a factory certificate and mandatory password change. Use only
disposable credentials. Supply `--source /path/to/frame.rgb` for video from
an existing 640x480 RGB24 file, e.g. one updated atomically by `bridge.py`.

### Verify QATENtion video through the ASUS firmware

Set `QA` to a QATENtion checkout with `build/qatention-hardware-check`.
This mode requires Python 3.13 or later, Linux user and network namespaces,
iproute2 and, for the x86 boot sector, NASM.

```sh
python3 scripts/qatention/asus.py build "$ASUS" \
    --hardware-check "$QA/build/qatention-hardware-check" \
    --guest "$QA/tests/qemu_guest.asm"
```

The launcher creates a network namespace with only loopback, routes the
factory certificate's IP (169.254.0.17) locally and uses the guest's
certificate chain for this run only. It completes first-login setup with
a random password inside the snapshot and passes credentials over stdin.
It leaves the host network, trust store and original ZIP unchanged.

The x86 PC uses AST2600 VGA and a simulated IPMI KCS controller. The test
checks the host's green screen, sends Space over QMP, checks the blue screen
and requires different refreshed frame hashes over two MegaRAC sessions.
Each session checks protocol, resolution, refresh, video replay and logout.
Omit `--guest` for a single session using a static frame or `--source`.
The EVB lacks ASUS board-specific FRU and sensor data. Expect EEPROM
warnings and randomized MAC addresses.

### Run ASUS USB, media and power tests

The ASUS I/O launcher wires MegaRAC to an initially powered-off PC with
AST2600 VGA and xHCI. It uses the firmware's vHub ports 6 (keyboard),
4 (mouse) and 2 (CD-ROM). USB Ethernet stays disconnected. GPIO V4 and I3
are the active-low power and reset buttons. GPIO V6 returns power good.
The bridge maps a short press to ACPI and a long hold to forced off.

For the automatic test, use the same Python and namespace setup as the
video test, a QATENtion source tree and its Qt build dependencies. Install
xorriso, cpio, kmod and a static BusyBox. The x86-64 kernel must match
the installed modules. Use `--release VERSION` for another installed kernel.
Set `ASUS` and `QA` as above.

```sh
cmake -S scripts/qatention/usb-key -B build-key -DQATENTION_SOURCE="$QA"
cmake --build build-key --target asus-client -j4
python3 scripts/qatention/asus_io.py build "$ASUS" \
    --client build-key/asus-client --kernel "/boot/vmlinuz-$(uname -r)" \
    --busybox /bin/busybox
```

Add `--accel kvm` for a KVM host. The BMC always uses TCG. The client
uses QATENtion's session and media APIs. A diskless Linux guest reports
Space press and release, absolute mouse coordinates and left button
events over serial. It mounts the virtual disc read-only, checks a fresh
256 KiB payload and reports removal. The power sequence checks standby,
boot, reset in the same VM, ACPI shutdown, forced off and restart. The
test sends input through the firmware and checks the guest independently.

For interactive use, supply a bootable raw disk instead of the test client.
Both the disk and firmware run as temporary snapshots. The launcher
forwards HTTPS to loopback, with the same factory certificate and initial
setup as the web test. Power on the host from the ASUS console. After
disconnecting a console while the PC is off, the firmware can spend tens
of seconds releasing USB keys. Allow the previous session to finish
logging out before reconnecting.

```sh
python3 scripts/qatention/asus_io.py build "$ASUS" --disk "$DISK" --accel kvm
```

## Supermicro X11 and X14

Use the client build and Linux guest dependencies described below for
X12 and X13. Build QEMU with libjpeg development files installed and use
a QATENtion checkout with CGI share controls and OpenBMC support. For X11,
run as an unprivileged user with Linux user and network namespaces enabled.
Install Samba (`smbd`), iproute2 (`ip`) and util-linux (`unshare`) on PATH.

* X11SSL-F uses `X11SSL-F_3.7_AS1.82_SUM2.15.0-p1.zip`.
* X14SAE-F uses `BMC_X14AST2600-C601MS_20260505_01.03.11.01_STDsph.zip`.

```bash
python3 scripts/qatention/supermicro.py build X11 "$X11_ZIP" \
    --client build-key/asus-client --kernel "/boot/vmlinuz-$(uname -r)" \
    --busybox /bin/busybox
python3 scripts/qatention/supermicro.py build X14 "$X14_ZIP" \
    --client build-key/asus-client --kernel "/boot/vmlinuz-$(uname -r)" \
    --busybox /bin/busybox
```

X11 uses the 128 MiB AST2400 machine, disposable X10-style U-Boot
network settings, C0 power feedback and E2/E3 buttons. The launcher puts
both VMs, QATENtion and a temporary read-only Samba server in a new network
namespace with only loopback. This confines SMB1, required by the firmware's
CIFS client, to the test. Inside this namespace the BMC reaches the share
through the slirp gateway at 10.0.3.2. The launcher configures the disposable
BMC's CD-ROM path. QATENtion exercises the Java TLS rejection, HTML5 fallback
and authenticated CGI share mount, status and eject commands. The viewer's
`/vm` returns a console banner, so this path needs a BMC share.

X14 uses the AST2600 EVB with 128 MiB SPI flash and the same power pins
as X12. In lab mode QEMU absorbs the X14 bootloader's stray write to
0x1688a8a8. OpenBMC uses the capture engine's JPEG mode. A private hub
keeps the secondary management interface isolated. The virtual PC uses
the NBD-backed CD on USB port 2 and the composite HID device on port 6.
The USB network interface on port 1 stays disconnected.

Both tests require Space press and release, a blue screen on release,
absolute mouse motion and clicks, a matching SHA-256 digest read from the
CD inside Linux, removal, reset, ACPI shutdown, forced off, cold boots and
logout.

## Supermicro X12 and X13 on the AST2600 EVB

Use the same Linux guest dependencies and client build as the ASUS I/O
test, Python 3.11 or newer, and a QATENtion checkout with Redfish iKVM
support. Supply the original vendor package for the selected board.

* X12STH-F uses `X12STH-F-LN4F-SYS_2.6_AS01.06.18_SAA1.6.0-p7.zip`.
* X13SAE-F uses `BMC_X13AST2600-F201MS_20260911_01.04.23_STDsph.zip`.

```bash
python3 scripts/qatention/supermicro.py build X12 "$X12_ZIP" \
    --client build-key/asus-client --kernel "/boot/vmlinuz-$(uname -r)" \
    --busybox /bin/busybox
```

Replace `X12 "$X12_ZIP"` with `X13 "$X13_ZIP"` for X13. The launcher
verifies the package and flash SHA-256, runs a private snapshot with
restricted networking and forwards HTTPS to loopback port 39443. The
client uses the factory login and accepts the self-signed certificate
only in this loopback test mode. Never point it at a live controller.

The PC starts off. Before sending power-on, the client verifies standby
and decodes the BMC's 800x600 screen. It pauses further frame requests
during the first power transition because polling the standby image
can disconnect the emulated viewer. The same session resumes video when
the BMC reports power on. Reconnect is disabled throughout the test.

Power cycles use H2, with power good on E2 and reset on H3. USB hub
ports 1 and 3 carry composite HID and the virtual CD. The guest paints
the 640x480 console green at boot and blue on Space release.
The test requires both colors over iKVM, keyboard and mouse events,
the correct ISO contents and removal, reset, ACPI shutdown, forced
power-off, cold boot and logout.

## Check the Supermicro X10 iKVM path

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
* The optional `video-source=PATH` machine property enables capture at
  0x1e700000. The Supermicro X11 model requires `-m 128M` and uses VIC
  IRQ 7 with a low alias for the upper 64 MiB. The AST2600 EVB uses GIC
  SPI 7 and physical DRAM addresses. Both block migration in this mode
  and keep the original stub when the property is absent.
* The encoder emits full ASPEED DCT frames with approximate quantization,
  luma detail and averaged chroma. It omits hardware scaling, differential
  updates, HQ refinement and precise hardware timing. The AST2600
  baseline JPEG path uses libjpeg with fixed settings for OpenBMC.
  Other firmware, resolutions and SoCs have not been validated.
* USB input travels through the firmware, the ASPEED virtual hub, usbredir
  sockets and the x86 xHCI controller. Virtual media uses its own socket.
  The media test covers read-only ISO access. Writable storage, sensors
  and a shared host IPMI controller remain outside these tests.
  The firmware-free CI tests do not boot vendor firmware.
