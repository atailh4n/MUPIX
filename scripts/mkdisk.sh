#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
#
# mkdisk.sh - generate disposable FAT32 test disk images (plan 0.10-03 B8).
#
# Usage:
#   scripts/mkdisk.sh [--size MiB] [--volid HEX] <output-dir>
#
# Options:
#   --size MiB    disk size in MiB (default 64, minimum 16)
#   --volid HEX   FAT32 volume id, 8 hex digits (default 4D555049)
#   -h, --help    print this header
#
# Images written into <output-dir>:
#   good-mbr.img   MBR, one FAT32 LBA partition (type 0x0C) with /dev, /usr
#                  and README.TXT - a mountable root volume
#   good-gpt.img   GPT, one EFI System partition with the same content
#   bad-bpb.img    MBR FAT32 partition whose BPB is corrupt: an invalid
#                  bytes-per-sector and no 0x55AA boot signature, so the
#                  fssrv FAT32 probe must reject it
#   dup-uuid.img   MBR, two FAT32 partitions with the SAME volume id, so a
#                  UUID= root match is ambiguous
#
# Every image is a plain file: no loop device, no mount and no root.
# The partition offset is passed to mkfs.fat (--offset) and to mtools
# (image@@offset).  mkfs.fat runs with --invariant and the fixed volume id,
# so repeated runs produce identical filesystem content.
#
# Requires: mkfs.fat (dosfstools), sfdisk (util-linux), mmd/mcopy (mtools).
#
# Example (also what CI runs):
#   scripts/mkdisk.sh build/diskimages
#   sfdisk -l build/diskimages/good-mbr.img

set -euo pipefail

SIZE_MIB=64
VOLID=4D555049
OUTDIR=""

usage()
{
    cat <<'EOF'
usage: scripts/mkdisk.sh [--size MiB] [--volid HEX] <output-dir>

Writes good-mbr.img, good-gpt.img, bad-bpb.img and dup-uuid.img.
Requires mkfs.fat (dosfstools), sfdisk (util-linux) and mtools.
EOF
}

die()
{
    echo "mkdisk: $*" >&2
    exit 1
}

while [ $# -gt 0 ]; do
    case "$1" in
        --size)
            [ $# -ge 2 ] || die "--size needs a value"
            SIZE_MIB=$2
            shift 2
            ;;
        --volid)
            [ $# -ge 2 ] || die "--volid needs a value"
            VOLID=$2
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        -*)
            die "unknown option $1"
            ;;
        *)
            [ -z "$OUTDIR" ] || die "more than one output directory"
            OUTDIR=$1
            shift
            ;;
    esac
done

[ -n "$OUTDIR" ] || { usage >&2; exit 2; }

case "$SIZE_MIB" in
    ''|*[!0-9]*) die "--size must be a number of MiB" ;;
esac
[ "$SIZE_MIB" -ge 16 ] || die "--size must be at least 16 MiB"
case "$VOLID" in
    ????????) ;;
    *) die "--volid must be exactly 8 hex digits" ;;
esac
case "$VOLID" in
    *[!0-9A-Fa-f]*) die "--volid must be exactly 8 hex digits" ;;
esac

for tool in mkfs.fat sfdisk mmd mcopy; do
    command -v "$tool" >/dev/null 2>&1 ||
        die "missing $tool (install dosfstools, fdisk/util-linux and mtools)"
done

mkdir -p "$OUTDIR"

SECTOR=512
TOTAL_SECTORS=$((SIZE_MIB * 2048))     # 512-byte sectors
PART_START=2048                       # 1 MiB alignment
TAIL_SECTORS=2048                     # room for a GPT backup header
PART_SECTORS=$((TOTAL_SECTORS - PART_START - TAIL_SECTORS))
PART_KIB=$((PART_SECTORS / 2))         # mkfs.fat BLOCKS are 1 KiB
PART_OFFSET=$((PART_START * SECTOR))   # byte offset for mtools

[ "$PART_SECTORS" -gt 0 ] || die "disk too small for one partition"

# mkfs_fat <image> <offset-bytes> <sectors> <volid>
#
# The explicit block count keeps the filesystem inside its partition; the
# "block count mismatch" note mkfs.fat then prints is expected and filtered.
mkfs_fat()
{
    local img=$1 off=$2 secs=$3 volid=$4 err rc

    err=$(mktemp)
    rc=0
    mkfs.fat -F 32 --invariant -i "$volid" -n MUPIX \
        --offset=$((off / SECTOR)) "$img" $((secs / 2)) \
        >/dev/null 2>"$err" || rc=$?
    grep -v 'block count mismatch' "$err" >&2 || true
    rm -f "$err"
    return $rc
}

# populate <image> <offset-bytes> <marker-text>
populate()
{
    local img=$1 off=$2 text=$3
    local tmp

    tmp=$(mktemp)
    printf '%s\n' "$text" > "$tmp"
    mmd -i "$img@@$off" ::/dev ::/usr
    mcopy -i "$img@@$off" "$tmp" ::/README.TXT
    rm -f "$tmp"
}

# new_image <path> <sectors>
new_image()
{
    : > "$1"
    truncate -s $(( $2 * SECTOR )) "$1"
}

# --- good MBR image -------------------------------------------------
IMG="$OUTDIR/good-mbr.img"
new_image "$IMG" "$TOTAL_SECTORS"
printf 'label: dos\nstart=%d, size=%d, type=c\n' \
    "$PART_START" "$PART_SECTORS" | sfdisk --quiet "$IMG"
mkfs_fat "$IMG" "$PART_OFFSET" "$PART_SECTORS" "$VOLID"
populate "$IMG" "$PART_OFFSET" "MUPIX FAT32 root volume (MBR)"

# --- good GPT image -------------------------------------------------
IMG="$OUTDIR/good-gpt.img"
new_image "$IMG" "$TOTAL_SECTORS"
printf 'label: gpt\nstart=%d, size=%d, type=U\n' \
    "$PART_START" "$PART_SECTORS" | sfdisk --quiet "$IMG"
mkfs_fat "$IMG" "$PART_OFFSET" "$PART_SECTORS" "$VOLID"
populate "$IMG" "$PART_OFFSET" "MUPIX FAT32 root volume (GPT)"

# --- corrupt BPB ----------------------------------------------------
IMG="$OUTDIR/bad-bpb.img"
cp "$OUTDIR/good-mbr.img" "$IMG"
# BytesPerSector (offset 0x0B) = 0x0201: not a power of two and not one of
# the accepted sizes; the 0x55AA boot signature is cleared as well.
printf '\x01\x02' | dd of="$IMG" bs=1 seek=$((PART_OFFSET + 0x0B)) \
    conv=notrunc status=none
printf '\x00\x00' | dd of="$IMG" bs=1 seek=$((PART_OFFSET + 510)) \
    conv=notrunc status=none

# --- duplicate volume id -------------------------------------------
IMG="$OUTDIR/dup-uuid.img"
new_image "$IMG" $((PART_START + 2 * PART_SECTORS + TAIL_SECTORS))
printf 'label: dos\nstart=%d, size=%d, type=c\nstart=%d, size=%d, type=c\n' \
    "$PART_START" "$PART_SECTORS" \
    $((PART_START + PART_SECTORS)) "$PART_SECTORS" | sfdisk --quiet "$IMG"
mkfs_fat "$IMG" "$PART_OFFSET" "$PART_SECTORS" "$VOLID"
mkfs_fat "$IMG" $((PART_OFFSET + PART_SECTORS * SECTOR)) "$PART_SECTORS" "$VOLID"
populate "$IMG" "$PART_OFFSET" "MUPIX FAT32 duplicate volume id"

echo "mkdisk: wrote 4 images to $OUTDIR (volume id $VOLID):"
for img in good-mbr.img good-gpt.img bad-bpb.img dup-uuid.img; do
    printf '  %-14s %s\n' "$img" "$(du -h "$OUTDIR/$img" | cut -f1)"
done
