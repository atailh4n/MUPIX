#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Boot MUPIX under QEMU, exercise the user-space network server in the shell
# and check the transcript.
#
#   scripts/run_nettest.sh [i386|riscv64]
#
# ONE NIC, ONE DRIVER (see kernel/include/kernel/config.h):
#   riscv64  the kernel gives the NIC up (CONFIG_KERNEL_NET=0 by default),
#            netsrv owns /devices/virtio-net, and nettest pings through the
#            server.  The kernel's own `ping` reports no network device -
#            that is expected: the NIC belongs to the server in this boot.
#   i386     the transport is virtio-pci and ring 3 cannot reach PCI config
#            space, so the kernel keeps the NIC (CONFIG_KERNEL_NET=1), netsrv
#            exits with one documented line, and nettest/ping use the kernel
#            stack.
#
# A host python http.server on 127.0.0.1:8000 serves hello.txt; QEMU
# user-mode networking maps the guest's 10.0.2.2 to the host loopback, so
# the guest HTTP GET reaches it.
set -e

ARCH=${1:-riscv64}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

make ARCH="$ARCH" >/dev/null

WWW=$(mktemp -d)
HTTP_PID=
trap 'if [ -n "$HTTP_PID" ]; then kill "$HTTP_PID" 2>/dev/null || true; fi; rm -rf "$WWW"' EXIT
printf 'hello from the mupix host web server\n' > "$WWW/hello.txt"
python3 -m http.server 8000 --bind 127.0.0.1 --directory "$WWW" >/dev/null 2>&1 &
HTTP_PID=$!
sleep 1

LOG="build/$ARCH/nettest.log"

if [ "$ARCH" = "i386" ]; then
    QEMU=(qemu-system-i386
        -kernel build/i386/kernel.bin
        -initrd build/i386/mupixfs.img
        -device virtio-net-pci,netdev=n0
        -netdev user,id=n0
        -serial stdio -display none -no-reboot)
    BOOT_WAIT=5
    NET_WAIT=40
else
    # One NIC: the server owns it, the kernel stack has no device.
    QEMU=(qemu-system-riscv64 -M virt -m 128M -nographic
        -kernel build/riscv64/kernel.bin
        -device virtio-net-device,netdev=n0
        -netdev user,id=n0)
    BOOT_WAIT=10
    NET_WAIT=45
fi

{
    sleep "$BOOT_WAIT"
    printf 'nettest\n'
    sleep "$NET_WAIT"
    printf 'ping -c 3 10.0.2.2\n'
    sleep 15
    printf 'shutdown\n'
} | timeout 240 "${QEMU[@]}" 2>&1 | tee "$LOG" || true

echo ""
echo "---- checks ----"
grep -q 'nettest: PASS' "$LOG" || { echo "FAIL: nettest"; exit 1; }
grep -q 'nettest: FAIL' "$LOG" && { echo "FAIL: nettest reported failures"; exit 1; }
if [ "$ARCH" = "riscv64" ]; then
    grep -q 'network server (ring 3)' "$LOG" || { echo "FAIL: nettest did not use the server"; exit 1; }
    grep -q 'netsrv: /devices/virtio-net ' "$LOG" || { echo "FAIL: the server did not take the NIC"; exit 1; }
    # The kernel gave the NIC up: its ping must say so instead of timing out.
    grep -q 'ping: no network device' "$LOG" || { echo "FAIL: the kernel ping did not report the missing device"; exit 1; }
else
    grep -q 'network server absent' "$LOG" || { echo "FAIL: i386 did not report the fallback"; exit 1; }
    grep -q 'netsrv: i386: no PCI config space' "$LOG" || { echo "FAIL: no i386 server message"; exit 1; }
    grep -q '0% packet loss' "$LOG" || { echo "FAIL: the kernel ping did not work"; exit 1; }
fi
echo "PASS: network server test in QEMU ($ARCH)"
