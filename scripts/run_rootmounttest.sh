#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Boot-argument root/usr selection scenarios (plan 0.10-03 section 5, B6).
#
#   BUILD_DIR=<dir> scripts/run_rootmounttest.sh [i386|riscv64]
#
# Boots the same kernel+initrd with different -append lines against
# disposable FAT32 disk images and checks init's console diagnostics:
#   - root= empty + rootflags=ro: rootflags are not applied (rw initrd)
#   - bad UUID: E_NOTFOUND, the initrd stays
#   - duplicate UUID: E_AMBIGUOUS
#   - MBR/GPT PARTUUID and /dev/<name> roots: switch succeeds
#   - root + usr on one volume: both mounts succeed (shared volume)
#   - a new root without /dev: E_SWITCH_FAILED
#   - a superfloppy root (whole-disk FAT32)
set -euo pipefail

# These runners boot test images: pack the profile test binaries.
export TEST_MODE=1

ARCH=${1:-i386}
BUILD_DIR=${BUILD_DIR:-build}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

if [ "$ARCH" != "i386" ] && [ "$ARCH" != "riscv64" ]; then
    echo "rootmounttest: supported architectures are i386 and riscv64" >&2
    exit 1
fi

WORK=$(mktemp -d "${BUILD_DIR%/}/rootmounttest-${ARCH}.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

if [ "$ARCH" = "riscv64" ]; then
    # kernel.bin embeds the initrd: build the image first, then link.
    make -j4 ARCH="$ARCH" BUILD_DIR="$BUILD_DIR" initrd >/dev/null
    make -j4 ARCH="$ARCH" BUILD_DIR="$BUILD_DIR" all >/dev/null
else
    make -j4 ARCH="$ARCH" BUILD_DIR="$BUILD_DIR" kernel initrd >/dev/null
fi

# Disk images: MBR, GPT, superfloppy, duplicate UUID, and a root without /dev.
python3 - "$WORK" <<'PY'
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path("scripts").resolve()))
from mk_uefi_img import Fat32Builder

work = Path(sys.argv[1])
SECTOR = 512

MBR_SERIAL = 0xAAAA1111
MBR_SIG = 0x11223344
NODEV_SERIAL = 0x11112222
SF_SERIAL = 0xCCCC3333
GPT_GUID = bytes.fromhex("0d0c0b0a0f0e11101213141516171819")  # raw on-disk
GPT_GUID_TEXT = "0a0b0c0d-0e0f-1011-1213-141516171819"
GPT_DISK_GUID = bytes(range(0x20, 0x30))
BASIC_DATA = bytes([0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
                    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7])

PART_LBA = 2048
PART_SECS = 96 * 1024 * 2  # 96 MiB


def fat(part_secs, hidden, label, serial, dirs, files):
    fs = Fat32Builder(part_secs, hidden, label)
    for d in dirs:
        fs.ensure_dir(tuple(d.split("/")))
    for name, content in files.items():
        fs.add_file(name, content)
    return fs


def patch_serial(path, byte_off, serial):
    with path.open("r+b") as f:
        f.seek(byte_off + 0x43)
        f.write(struct.pack("<I", serial))


def mbr_entry(sector, index, ptype, start, count):
    e = sector[446 + index * 16: 446 + (index + 1) * 16]
    e = bytearray(16)
    e[4] = ptype
    struct.pack_into("<I", e, 8, start)
    struct.pack_into("<I", e, 12, count)
    sector[446 + index * 16: 446 + (index + 1) * 16] = e


def write_mbr_disk(path, parts):
    """parts: list of (serial, dirs, files)."""
    total = PART_LBA + PART_SECS * len(parts) + 2048
    with path.open("wb") as f:
        f.truncate(total * SECTOR)
    mbr = bytearray(SECTOR)
    mbr[510] = 0x55
    mbr[511] = 0xAA
    struct.pack_into("<I", mbr, 0x1B8, MBR_SIG)
    for i, (serial, dirs, files) in enumerate(parts):
        start = PART_LBA + i * PART_SECS
        mbr_entry(mbr, i, 0x0C, start, PART_SECS)
    with path.open("r+b") as f:
        f.seek(0)
        f.write(mbr)
        for i, (serial, dirs, files) in enumerate(parts):
            start = PART_LBA + i * PART_SECS
            fat(PART_SECS, start, "MUPIX", serial, dirs, files).write_to_file(
                f, start * SECTOR)
    for i, (serial, dirs, files) in enumerate(parts):
        patch_serial(path, (PART_LBA + i * PART_SECS) * SECTOR, serial)


def crc32(data):
    import zlib
    return zlib.crc32(data) & 0xFFFFFFFF


def write_gpt_disk(path):
    total = PART_LBA + PART_SECS + 2048
    with path.open("wb") as f:
        f.truncate(total * SECTOR)
    mbr = bytearray(SECTOR)
    mbr[510] = 0x55
    mbr[511] = 0xAA
    mbr_entry(mbr, 0, 0xEE, 1, total - 1)
    header = bytearray(SECTOR)
    header[0:8] = b"EFI PART"
    struct.pack_into("<I", header, 8, 0x00010000)
    struct.pack_into("<I", header, 12, 92)
    struct.pack_into("<Q", header, 24, 1)
    struct.pack_into("<Q", header, 32, total - 1)
    struct.pack_into("<Q", header, 40, 34)
    struct.pack_into("<Q", header, 48, total - 34)
    header[56:72] = GPT_DISK_GUID
    struct.pack_into("<Q", header, 72, 2)
    struct.pack_into("<I", header, 80, 128)
    struct.pack_into("<I", header, 84, 128)
    entries = bytearray(128 * 128)
    entries[0:16] = BASIC_DATA
    entries[16:32] = GPT_GUID
    struct.pack_into("<Q", entries, 32, PART_LBA)
    struct.pack_into("<Q", entries, 40, PART_LBA + PART_SECS - 1)
    name = "MUPIX".encode("utf-16-le")
    entries[56:56 + len(name)] = name
    struct.pack_into("<I", header, 88, crc32(bytes(entries)))
    struct.pack_into("<I", header, 16, 0)
    struct.pack_into("<I", header, 16, crc32(bytes(header[:92])))
    with path.open("r+b") as f:
        f.seek(0)
        f.write(mbr)
        f.seek(SECTOR)
        f.write(header)
        f.seek(2 * SECTOR)
        f.write(entries)
        fat(PART_SECS, PART_LBA, "MUPIX", 0xDDDD4444,
            ["dev", "usr"], {"ROOTID.TXT": b"gpt root\n"}).write_to_file(
                f, PART_LBA * SECTOR)


def write_superfloppy(path):
    secs = PART_SECS
    with path.open("wb") as f:
        f.truncate(secs * SECTOR)
        fat(secs, 0, "MUPIX", SF_SERIAL, ["dev", "usr"],
            {"ROOTID.TXT": b"superfloppy root\n"}).write_to_file(f, 0)
    patch_serial(path, 0, SF_SERIAL)


# 1. MBR disk with one FAT32 partition (volume serial AAAA-1111).
write_mbr_disk(work / "mbr.img",
               [(MBR_SERIAL, ["dev", "usr"], {"ROOTID.TXT": b"mbr root\n"})])

# 2. Two partitions with the SAME serial: UUID is ambiguous.
write_mbr_disk(work / "ambig.img",
               [(MBR_SERIAL, ["dev", "usr"], {"A.TXT": b"a\n"}),
                (MBR_SERIAL, ["dev", "usr"], {"B.TXT": b"b\n"})])

# 2b. Two partitions with different serials: root and usr on distinct volumes.
DUAL_SERIAL = 0xEEEE2222
write_mbr_disk(work / "dual.img",
               [(MBR_SERIAL, ["dev", "usr"], {"ROOTID.TXT": b"dual root\n"}),
                (DUAL_SERIAL, ["data"], {"USR.TXT": b"usr volume\n"})])

# 3. A FAT32 root without /dev: root_switch must fail -ENOENT.
write_mbr_disk(work / "nodev.img",
               [(NODEV_SERIAL, ["usr"], {"ROOTID.TXT": b"no dev\n"})])

# 4. GPT disk with a known unique partition GUID.
write_gpt_disk(work / "gpt.img")

# 5. Superfloppy (whole-disk FAT32, no partition table).
write_superfloppy(work / "sf.img")

(work / "ident.txt").write_text(
    f"mbr_serial={MBR_SERIAL:08x}\n"
    f"mbr_sig={MBR_SIG:08x}\n"
    f"nodev_serial={NODEV_SERIAL:08x}\n"
    f"sf_serial={SF_SERIAL:08x}\n"
    f"dual_serial={DUAL_SERIAL:08x}\n"
    f"gpt_guid={GPT_GUID_TEXT}\n")
PY

read -r MBR_SERIAL MBR_SIG NODEV_SERIAL SF_SERIAL DUAL_SERIAL GPT_GUID_TEXT < <(
    python3 - "$WORK/ident.txt" <<'PY'
import sys
from pathlib import Path
v = dict(line.strip().split("=", 1) for line in Path(sys.argv[1]).read_text().splitlines())
print(v["mbr_serial"], v["mbr_sig"], v["nodev_serial"], v["sf_serial"],
      v["dual_serial"], v["gpt_guid"])
PY
)

# FAT serial text is high word first: 0xAAAA1111 -> "AAAA-1111".
uuid_of() {
    python3 - "$1" <<'PY'
import sys
v = int(sys.argv[1], 16)
print(f"{v >> 16:04X}-{v & 0xFFFF:04X}")
PY
}
MBR_UUID=$(uuid_of "$MBR_SERIAL")
NODEV_UUID=$(uuid_of "$NODEV_SERIAL")
SF_UUID=$(uuid_of "$SF_SERIAL")
DUAL_UUID=$(uuid_of "$DUAL_SERIAL")
MBR_PARTUUID=$(printf '%08x-01' "$((16#$MBR_SIG))")

if [ "$ARCH" = "i386" ]; then
    DISK_NAME=hda
    KERNEL="$BUILD_DIR/i386/kernel.bin"
    INITRD="$BUILD_DIR/i386/mupixfs.img"
else
    DISK_NAME=vda
    KERNEL="$BUILD_DIR/riscv64/kernel.bin"
    INITRD=""
fi

python3 - "$ARCH" "$WORK" "$KERNEL" "$INITRD" "$DISK_NAME" \
    "$MBR_UUID" "$NODEV_UUID" "$SF_UUID" "$DUAL_UUID" "$MBR_PARTUUID" \
    "$GPT_GUID_TEXT" <<'PY'
import os
import re
import select
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path("scripts").resolve()))
from qemu_accel import accel_args

(arch, work, kernel, initrd, disk_name, mbr_uuid, nodev_uuid, sf_uuid,
 dual_uuid, mbr_partuuid, gpt_guid) = sys.argv[1:12]
work = Path(work)

if arch == "i386":
    qemu = ["qemu-system-i386", *accel_args("i386"), "-smp", "2",
            "-kernel", kernel, "-initrd", initrd,
            "-drive", f"file={work}/{{disk}},format=raw,if=ide,index=0",
            "-serial", "stdio", "-display", "none", "-no-reboot"]
else:
    qemu = ["qemu-system-riscv64", *accel_args("riscv64"), "-M", "virt",
            "-m", "128M", "-smp", "2", "-kernel", kernel,
            "-drive", f"file={work}/{{disk}},format=raw,if=none,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-serial", "stdio", "-display", "none", "-no-reboot"]

SCENARIOS = [
    # name, disk, append, must-match regexes
    ("empty root + rootflags=ro",
     "mbr.img", "root= rootflags=ro rootdelay=2",
     [r"init: root=ramfs: rootflags ignored"]),
    ("no root at all",
     "mbr.img", "rootdelay=2",
     [r"MUPIX Shell"]),
    ("bad UUID",
     "mbr.img", "root=UUID=DEAD-0000 rootdelay=2",
     [r"init: root=UUID=DEAD-0000: E_NOTFOUND"]),
    ("ambiguous UUID",
     "ambig.img", f"root=UUID={mbr_uuid} rootdelay=2",
     [r"init: root=UUID=%s: E_AMBIGUOUS" % mbr_uuid]),
    ("MBR PARTUUID root",
     "mbr.img", f"root=PARTUUID={mbr_partuuid} rootdelay=2",
     [r"init: root switched to the selected volume"]),
    ("GPT PARTUUID root",
     "gpt.img", f"root=PARTUUID={gpt_guid} rootdelay=2",
     [r"init: root switched to the selected volume"]),
    ("/dev name root",
     "mbr.img", f"root=/dev/{disk_name}1 rootdelay=2",
     [r"init: root switched to the selected volume"]),
    ("UUID root + usr",
     "mbr.img", f"root=UUID={mbr_uuid} usr=UUID={mbr_uuid} rootdelay=2",
     [r"init: root switched to the selected volume",
      r"init: usr mounted over /usr"]),
    ("root + usr on two volumes",
     "dual.img", f"root=UUID={mbr_uuid} usr=UUID={dual_uuid} rootdelay=2",
     [r"init: root switched to the selected volume",
      r"init: usr mounted over /usr"]),
    ("superfloppy root",
     "sf.img", f"root=UUID={sf_uuid} rootdelay=2",
     [r"init: root switched to the selected volume"]),
    ("new root without /dev",
     "nodev.img", f"root=UUID={nodev_uuid} rootdelay=2",
     [r"init: root=UUID=%s: E_SWITCH_FAILED" % nodev_uuid]),
]

failures = 0
for name, disk, append, expected in SCENARIOS:
    args = [a.replace("{disk}", disk) for a in qemu]
    if append:
        args += ["-append", append]
    print(f"\n=== rootmount [{arch}] {name} (-append {append!r}) ===")
    out = bytearray()
    with subprocess.Popen(args, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as vm:
        deadline = time.monotonic() + 40
        try:
            while True:
                rem = deadline - time.monotonic()
                if rem <= 0 or not select.select([vm.stdout], [], [], rem)[0]:
                    break
                chunk = os.read(vm.stdout.fileno(), 4096)
                if not chunk:
                    break
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                out.extend(chunk)
                text = bytes(out).replace(b"\r", b"").decode(errors="replace")
                if all(re.search(e, text) for e in expected):
                    break
                if "E_AMBIGUOUS" in text or "E_SWITCH_FAILED" in text:
                    # Terminal diagnostics: give init a moment to settle.
                    pass
        finally:
            vm.terminate()
            try:
                vm.wait(timeout=5)
            except subprocess.TimeoutExpired:
                vm.kill()
    text = bytes(out).replace(b"\r", b"").decode(errors="replace")
    ok = all(re.search(e, text) for e in expected)
    for e in expected:
        found = re.search(e, text) is not None
        print(f"{'PASS' if found else 'FAIL'}: {name}: /{e}/")
        if not found:
            ok = False
    if not ok:
        failures += 1

print()
if failures:
    sys.exit(f"rootmount scenarios FAILED ({failures})")
print("PASS: root/usr boot-argument scenarios")
PY
