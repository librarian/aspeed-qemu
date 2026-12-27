#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
set -eu
cd "${1:-build-qatention}"
ninja -j "${JOBS:-4}" tests/qtest/aspeed-vhub-test tests/qtest/usb-export-test \
    tests/qtest/usb-net-test qemu-system-arm
export QTEST_QEMU_BINARY="$PWD/qemu-system-arm"
for test in aspeed-vhub usb-export usb-net; do
    "tests/qtest/$test-test"
done
