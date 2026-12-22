#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# scripts/test_profiles.sh - Verify MUPIX 0.7-F modular build profiles.
#
# Proves that from the exact same source tree:
#   - PROFILE=bare     needs no service manager and accepts a replacement ELF
#   - PROFILE=minimal  produces a lean bootable initrd (no display/tests/extra servers)
#   - PROFILE=headless produces a service-only initrd (no shell, no display)
#   - PROFILE=default  produces the full standard developer initrd
#   - PROFILE=full     produces the extended initrd with auto-discovered drivers/*
#                      and merged /drivers.conf manifests
#   - All profiles build cleanly across i386, amd64, and riscv64 without clean.
set -euo pipefail

# These runners boot test images: pack the profile test binaries.
export TEST_MODE=1
out=${BUILD_DIR:-build}

list_mupixfs() {
    python3 - "$1" <<'PY'
import struct, sys
data = open(sys.argv[1], "rb").read()
magic, nfiles, img_sz = struct.unpack_from("<4sII", data, 0)
assert magic == b"MFF1", f"bad magic: {magic!r}"
names = []
off = 12
for _ in range(nfiles):
    raw_name, foff, fsz = struct.unpack_from("<64sII", data, off)
    names.append(raw_name.split(b"\0", 1)[0].decode("ascii"))
    off += 72
print(" ".join(names))
PY
}

assert_has() {
    local files="$1" needle="$2" label="$3"
    if ! printf ' %s ' "$files" | grep -q " $needle "; then
        echo "FAIL [$label]: expected '$needle' in image ($files)" >&2
        exit 1
    fi
}

assert_not_has() {
    local files="$1" needle="$2" label="$3"
    if printf ' %s ' "$files" | grep -q " $needle "; then
        echo "FAIL [$label]: unexpected '$needle' in image" >&2
        exit 1
    fi
}

echo "=== MUPIX 0.7-F Modular Profile Verification ==="

# 1. Verify unknown profile fails fast.
if make ARCH=amd64 PROFILE=does-not-exist profile-info >/dev/null 2>&1; then
    echo "FAIL: unknown PROFILE should fail" >&2
    exit 1
fi
echo "  PASS: unknown PROFILE rejected cleanly"

# 2. Build and inspect the managed profiles on amd64.
make ARCH=amd64 PROFILE=minimal >/dev/null
MIN_FILES=$(list_mupixfs "$out/amd64/mupixfs.img")
MIN_SIZE=$(stat -c %s "$out/amd64/mupixfs.img")
assert_has "$MIN_FILES" "init" "amd64/minimal"
assert_has "$MIN_FILES" "shell" "amd64/minimal"
assert_has "$MIN_FILES" "drvmgr" "amd64/minimal"
assert_has "$MIN_FILES" "drvctl" "amd64/minimal"
assert_has "$MIN_FILES" "svcctl" "amd64/minimal"
assert_has "$MIN_FILES" "services.conf" "amd64/minimal"
assert_has "$MIN_FILES" "drivers.conf" "amd64/minimal"
assert_not_has "$MIN_FILES" "dispsrv" "amd64/minimal"
assert_not_has "$MIN_FILES" "blksrv" "amd64/minimal"
assert_not_has "$MIN_FILES" "netsrv" "amd64/minimal"
assert_not_has "$MIN_FILES" "thtest" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_null" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_virtio_blk" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_virtio_net" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_nvme" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_xhci" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_usb_hid" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_usb_msc" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_ahci" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_e1000" "amd64/minimal"
assert_not_has "$MIN_FILES" "drv_hda" "amd64/minimal"
assert_not_has "$MIN_FILES" "lsusb" "amd64/minimal"
assert_not_has "$MIN_FILES" "powerctl" "amd64/minimal"
echo "  PASS: amd64 PROFILE=minimal ($(echo "$MIN_FILES" | wc -w) files, $MIN_SIZE bytes)"

make ARCH=amd64 PROFILE=headless >/dev/null
HDL_FILES=$(list_mupixfs "$out/amd64/mupixfs.img")
assert_has "$HDL_FILES" "init" "amd64/headless"
assert_has "$HDL_FILES" "blksrv" "amd64/headless"
assert_has "$HDL_FILES" "fssrv" "amd64/headless"
assert_has "$HDL_FILES" "netsrv" "amd64/headless"
assert_has "$HDL_FILES" "drvmgr" "amd64/headless"
assert_not_has "$HDL_FILES" "shell" "amd64/headless"
assert_not_has "$HDL_FILES" "dispsrv" "amd64/headless"
assert_not_has "$HDL_FILES" "thtest" "amd64/headless"
echo "  PASS: amd64 PROFILE=headless ($(echo "$HDL_FILES" | wc -w) files)"

make ARCH=amd64 PROFILE=full >/dev/null
FULL_FILES=$(list_mupixfs "$out/amd64/mupixfs.img")
FULL_SIZE=$(stat -c %s "$out/amd64/mupixfs.img")
assert_has "$FULL_FILES" "init" "amd64/full"
assert_has "$FULL_FILES" "shell" "amd64/full"
assert_has "$FULL_FILES" "dispsrv" "amd64/full"
assert_has "$FULL_FILES" "thtest" "amd64/full"
assert_has "$FULL_FILES" "drv_null" "amd64/full"
assert_has "$FULL_FILES" "drv_virtio_blk" "amd64/full"
assert_has "$FULL_FILES" "drv_virtio_net" "amd64/full"
assert_has "$FULL_FILES" "drv_nvme" "amd64/full"
assert_has "$FULL_FILES" "drv_xhci" "amd64/full"
assert_has "$FULL_FILES" "drv_usb_hid" "amd64/full"
assert_has "$FULL_FILES" "drv_usb_msc" "amd64/full"
assert_has "$FULL_FILES" "drv_ahci" "amd64/full"
assert_has "$FULL_FILES" "drv_e1000" "amd64/full"
assert_has "$FULL_FILES" "drv_hda" "amd64/full"
assert_has "$FULL_FILES" "lsusb" "amd64/full"
assert_has "$FULL_FILES" "powerctl" "amd64/full"
if ! grep -q "name=null-virtual" "$out/amd64/drivers.conf"; then
    echo "FAIL [amd64/full]: drivers/null/manifest.conf not merged into drivers.conf" >&2
    exit 1
fi
if ! grep -q "name=virtio-blk-pci-modern" "$out/amd64/drivers.conf"; then
    echo "FAIL [amd64/full]: drivers/virtio_blk/manifest.conf not merged into drivers.conf" >&2
    exit 1
fi
if ! grep -q "name=virtio-net-pci-modern" "$out/amd64/drivers.conf"; then
    echo "FAIL [amd64/full]: drivers/virtio_net/manifest.conf not merged into drivers.conf" >&2
    exit 1
fi
if ! grep -q "exec=/drv_nvme" "$out/amd64/drivers.conf"; then
    echo "FAIL [amd64/full]: drivers/nvme/manifest.conf not merged into drivers.conf" >&2
    exit 1
fi
if ! grep -q "exec=/drv_xhci" "$out/amd64/drivers.conf"; then
    echo "FAIL [amd64/full]: drivers/xhci/manifest.conf not merged into drivers.conf" >&2
    exit 1
fi
if ! grep -q "exec=/drv_ahci" "$out/amd64/drivers.conf"; then
    echo "FAIL [amd64/full]: drivers/ahci/manifest.conf not merged into drivers.conf" >&2
    exit 1
fi
if ! grep -q "exec=/drv_e1000" "$out/amd64/drivers.conf"; then
    echo "FAIL [amd64/full]: drivers/e1000/manifest.conf not merged into drivers.conf" >&2
    exit 1
fi
if ! grep -q "exec=/drv_hda" "$out/amd64/drivers.conf"; then
    echo "FAIL [amd64/full]: drivers/hda/manifest.conf not merged into drivers.conf" >&2
    exit 1
fi
if [ "$MIN_SIZE" -ge "$FULL_SIZE" ]; then
    echo "FAIL: minimal ($MIN_SIZE) should be smaller than full ($FULL_SIZE)" >&2
    exit 1
fi
echo "  PASS: amd64 PROFILE=full ($(echo "$FULL_FILES" | wc -w) files, $FULL_SIZE bytes, drv_null + drv_virtio_blk + drv_nvme + drv_xhci + manifests merged)"

# Changing components without changing the profile name must repack the image.
make ARCH=amd64 PROFILE=full PROFILE_INCLUDE_TESTS=0 >/dev/null
NO_TESTS=$(list_mupixfs "$out/amd64/mupixfs.img")
assert_not_has "$NO_TESTS" devtest "amd64/full without tests"
assert_has "$NO_TESTS" drv_null "amd64/full without tests"
make ARCH=amd64 PROFILE=full >/dev/null
assert_has "$(list_mupixfs "$out/amd64/mupixfs.img")" devtest "amd64/full restored"

# 3. Verify i386 minimal & full profiles.
make ARCH=i386 PROFILE=minimal >/dev/null
I386_MIN=$(list_mupixfs "$out/i386/mupixfs.img")
assert_has "$I386_MIN" "init" "i386/minimal"
assert_not_has "$I386_MIN" "dispsrv" "i386/minimal"
assert_not_has "$I386_MIN" "drv_null" "i386/minimal"
echo "  PASS: i386 PROFILE=minimal ($(echo "$I386_MIN" | wc -w) files)"

make ARCH=i386 PROFILE=full >/dev/null
I386_FULL=$(list_mupixfs "$out/i386/mupixfs.img")
assert_has "$I386_FULL" "drv_null" "i386/full"
assert_has "$I386_FULL" "drv_virtio_blk" "i386/full"
assert_has "$I386_FULL" "drv_virtio_net" "i386/full"
assert_has "$I386_FULL" "drv_nvme" "i386/full"
assert_has "$I386_FULL" "drv_xhci" "i386/full"
assert_has "$I386_FULL" "drv_usb_hid" "i386/full"
assert_has "$I386_FULL" "drv_usb_msc" "i386/full"
assert_has "$I386_FULL" "drv_ahci" "i386/full"
assert_has "$I386_FULL" "drv_e1000" "i386/full"
assert_has "$I386_FULL" "drv_hda" "i386/full"
assert_has "$I386_FULL" "powerctl" "i386/full"
assert_has "$I386_FULL" "dispsrv" "i386/full"
echo "  PASS: i386 PROFILE=full ($(echo "$I386_FULL" | wc -w) files)"

# 4. Verify riscv64 minimal & full profiles (embedded initrd).
make ARCH=riscv64 PROFILE=minimal >/dev/null
R64_MIN=$(list_mupixfs "$out/riscv64/initrd/mupixfs.img")
assert_has "$R64_MIN" "init" "riscv64/minimal"
assert_has "$R64_MIN" "hello.txt" "riscv64/minimal"
assert_not_has "$R64_MIN" "dispsrv" "riscv64/minimal"
assert_not_has "$R64_MIN" "drv_null" "riscv64/minimal"
echo "  PASS: riscv64 PROFILE=minimal ($(echo "$R64_MIN" | wc -w) files)"

make ARCH=riscv64 PROFILE=full >/dev/null
R64_FULL=$(list_mupixfs "$out/riscv64/initrd/mupixfs.img")
assert_has "$R64_FULL" "drv_null" "riscv64/full"
assert_has "$R64_FULL" "drv_virtio_blk" "riscv64/full"
assert_has "$R64_FULL" "drv_virtio_net" "riscv64/full"
assert_has "$R64_FULL" "drv_nvme" "riscv64/full"
assert_has "$R64_FULL" "drv_xhci" "riscv64/full"
assert_has "$R64_FULL" "drv_usb_hid" "riscv64/full"
assert_has "$R64_FULL" "drv_usb_msc" "riscv64/full"
assert_has "$R64_FULL" "drv_ahci" "riscv64/full"
assert_has "$R64_FULL" "drv_e1000" "riscv64/full"
assert_has "$R64_FULL" "drv_hda" "riscv64/full"
assert_has "$R64_FULL" "powerctl" "riscv64/full"
assert_has "$R64_FULL" "dispsrv" "riscv64/full"
echo "  PASS: riscv64 PROFILE=full ($(echo "$R64_FULL" | wc -w) files)"

# Also boot-pack the service-only profile on the remaining architectures.
for arch in i386 riscv64; do
    if ! make ARCH="$arch" PROFILE=headless > "$out/headless-$arch.log" 2>&1; then
        echo "FAIL: make ARCH=$arch PROFILE=headless" >&2
        tail -40 "$out/headless-$arch.log" >&2
        exit 1
    fi
    image="$out/$arch/mupixfs.img"
    if [ "$arch" = riscv64 ]; then image="$out/$arch/initrd/mupixfs.img"; fi
    files=$(list_mupixfs "$image")
    assert_has "$files" drvmgr "$arch/headless"
    assert_not_has "$files" shell "$arch/headless"
    assert_not_has "$files" drv_null "$arch/headless"
done

# Every image carries the /dev mount marker (dev/.keep); compare the
# program payload without it.
list_payload() {
    tr ' ' '\n' <<<"$(list_mupixfs "$1")" | grep -v '^dev/\.keep$' |
        tr '\n' ' ' | sed 's/ $//'
}

# 5. Switch without cleaning, including an older ELF with a different name.
for arch in i386 amd64 riscv64; do
    dir="$out/$arch"
    image="$dir/mupixfs.img"
    if [ "$arch" = riscv64 ]; then image="$dir/initrd/mupixfs.img"; fi
    make ARCH="$arch" PROFILE=bare initrd >/dev/null
    files=$(list_mupixfs "$image")
    for name in init ls ps shell; do assert_has "$files" "$name" "$arch/bare"; done
    assert_has "$files" "dev/.keep" "$arch/bare"
    test "$(wc -w <<<"$(list_payload "$image")")" -eq 4
    cmp "$dir/user/rescue/rescue" "$dir/boot/init"
    make ARCH="$arch" PROFILE=bare INIT_ELF="$dir/user/init/init" initrd >/dev/null
    test "$(list_payload "$image")" = init
    cmp "$dir/user/init/init" "$dir/boot/init"
    make ARCH="$arch" PROFILE=bare INIT_ELF="$dir/user/rescue/rescue" \
        INITRD_EXTRA="$dir/user/shell/shell" initrd >/dev/null
    test "$(list_payload "$image")" = "init shell"
    cmp "$dir/user/rescue/rescue" "$dir/boot/init"
    echo "  PASS: $arch bare and custom init images"
done

# 6. Restore default profile on all three architectures.
make ARCH=i386 PROFILE=default >/dev/null
make ARCH=amd64 PROFILE=default >/dev/null
make ARCH=riscv64 PROFILE=default >/dev/null
DEF_FILES=$(list_mupixfs "$out/amd64/mupixfs.img")
assert_has "$DEF_FILES" "dispsrv" "amd64/default"
assert_has "$DEF_FILES" "lsusb" "amd64/default"
assert_has "$DEF_FILES" "powerctl" "amd64/default"
assert_not_has "$DEF_FILES" "drv_null" "amd64/default"
assert_not_has "$DEF_FILES" "drv_virtio_blk" "amd64/default"
assert_not_has "$DEF_FILES" "drv_virtio_net" "amd64/default"
assert_not_has "$DEF_FILES" "drv_nvme" "amd64/default"
assert_not_has "$DEF_FILES" "drv_xhci" "amd64/default"
assert_not_has "$DEF_FILES" "drv_usb_hid" "amd64/default"
assert_not_has "$DEF_FILES" "drv_usb_msc" "amd64/default"
assert_not_has "$DEF_FILES" "drv_ahci" "amd64/default"
assert_not_has "$DEF_FILES" "drv_e1000" "amd64/default"
assert_not_has "$DEF_FILES" "drv_hda" "amd64/default"
echo "  PASS: restored PROFILE=default across i386, amd64, riscv64"
echo "=== All modular profile checks PASSED ==="
