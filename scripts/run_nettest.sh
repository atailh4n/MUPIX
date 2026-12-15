#!/bin/bash
# Boot MUPIX under QEMU, exercise the user-space network server in the shell
# and check the transcript.
#
#   scripts/run_nettest.sh [i386|riscv64]
#
# riscv64 gets TWO virtio-net devices: the kernel drives the first one and
# the user-space network server (user/netsrv) owns the second, so the
# kernel's own ping command still works in the same boot.  i386 has one
# virtio-net-pci device: the server cannot drive the virtio-pci transport
# from ring 3 (no PCI config access) and exits with the documented message;
# nettest then exercises the kernel stack as the fallback.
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
    QEMU=(qemu-system-riscv64 -M virt -m 128M -nographic
        -kernel build/riscv64/kernel.bin
        -device virtio-net-device,netdev=n0
        -netdev user,id=n0
        -device virtio-net-device,netdev=n1
        -netdev user,id=n1)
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
    grep -q 'network server on fd 9' "$LOG" || { echo "FAIL: nettest did not use the server"; exit 1; }
    grep -q 'netsrv: /devices/virtio-net1' "$LOG" || { echo "FAIL: the server did not take the second NIC"; exit 1; }
    grep -q '0% packet loss' "$LOG" || { echo "FAIL: the kernel ping did not work"; exit 1; }
else
    grep -q 'network server absent' "$LOG" || { echo "FAIL: i386 did not report the fallback"; exit 1; }
    # The console server interleaves output, so match the stable prefix.
    grep -q 'netsrv: i386:' "$LOG" || { echo "FAIL: no i386 server message"; exit 1; }
    grep -q '0% packet loss' "$LOG" || { echo "FAIL: the kernel ping did not work"; exit 1; }
fi
echo "PASS: network server test in QEMU ($ARCH)"
