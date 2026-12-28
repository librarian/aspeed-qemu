#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
pkg-config --exists libjpeg || { echo "Install libjpeg development files for X14" >&2; exit 1; }
src=$(cd "$(dirname "$0")/../.." && pwd)
build=${1:-"$src/build-qatention"}
mkdir -p "$build"
cd "$build"
"$src/configure" --target-list=arm-softmmu,x86_64-softmmu \
    --without-default-features --without-default-devices \
    --with-devices-arm=qatention --with-devices-x86_64=qatention \
    --enable-tcg --enable-usb-redir --enable-tests --enable-hmp \
    --enable-kvm --enable-pixman --enable-slirp \
    --enable-seccomp --enable-fdt=system --disable-docs --disable-tools \
    --disable-debug-info --disable-werror
ninja -j "${JOBS:-4}" qemu-system-arm qemu-system-x86_64
