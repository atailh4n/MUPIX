#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
"""
scripts/mk_uefi_img.py - Create a UEFI-bootable GPT + FAT32 disk image.

Pure Python (standard library only: no mkfs.fat, mtools, parted, or root
mount required).  Produces a raw disk image with:
  - Protective MBR (LBA 0)
  - Primary and Backup GPT headers & 128-entry tables with IEEE CRC32
  - 1 MiB-aligned EFI System Partition (GUID C12A7328-F81F-11D2-BA4B-00A0C93EC93B)
  - Strictly Microsoft-spec compliant FAT32 filesystem (>= 65,525 clusters,
    FSInfo sector, backup boot sector at LBA 6, two synchronized FAT copies)
  - Files placed at arbitrary paths (strict 8.3 names supported directly)

Usage:
    mk_uefi_img.py <output.img> <size_mb> <dest_path=host_file> ...

Example:
    mk_uefi_img.py build/amd64/mupix-uefi.img 40 \
        EFI/BOOT/BOOTX64.EFI=build/amd64/BOOTX64.EFI \
        boot/grub/grub.cfg=iso/boot/grub/grub_amd64.cfg \
        boot/kernel.bin=build/amd64/kernel.bin \
        boot/mupixfs.img=build/amd64/mupixfs.img
"""

import os
import struct
import sys
import uuid
import zlib

SECTOR_SIZE = 512
ESP_START_LBA = 2048  # 1 MiB alignment
GPT_ENTRIES = 128
GPT_ENTRY_SIZE = 128
GPT_TABLE_SECTORS = (GPT_ENTRIES * GPT_ENTRY_SIZE) // SECTOR_SIZE  # 32

# RFC 4122 / UEFI mixed-endian GUID for EFI System Partition:
# C12A7328-F81F-11D2-BA4B-00A0C93EC93B
ESP_TYPE_GUID = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def encode_83_name(name: str) -> bytes:
    """Convert an ASCII filename into a FAT 11-byte 8.3 directory entry name."""
    if name in (".", ".."):
        return name.encode("ascii").ljust(11, b" ")
    upper = name.upper()
    if "." in upper:
        base, ext = upper.rsplit(".", 1)
    else:
        base, ext = upper, ""
    if not base or len(base) > 8 or len(ext) > 3:
        raise ValueError(f"Name '{name}' is not a valid 8.3 FAT filename")
    for ch in base + ext:
        if ord(ch) < 0x20 or ch in '"*+,/:;<=>?[\\]|':
            raise ValueError(f"Illegal FAT 8.3 character '{ch}' in '{name}'")
    return (base.ljust(8, " ") + ext.ljust(3, " ")).encode("ascii")


def make_dirent(name: str, attr: int, first_cluster: int, size: int) -> bytes:
    name83 = encode_83_name(name)
    cl_hi = (first_cluster >> 16) & 0xFFFF
    cl_lo = first_cluster & 0xFFFF
    # Fixed reproducible timestamp: 2026-01-01 00:00:00
    fat_date = ((2026 - 1980) << 9) | (1 << 5) | 1
    fat_time = 0
    return struct.pack(
        "<11sBBBHHHHHHHL",
        name83,
        attr,
        0,          # NTRes
        0,          # CrtTimeTenth
        fat_time,   # CrtTime
        fat_date,   # CrtDate
        fat_date,   # LstAccDate
        cl_hi,      # FstClusHI
        fat_time,   # WrtTime
        fat_date,   # WrtDate
        cl_lo,      # FstClusLO
        size,       # FileSize
    )


class Fat32Builder:
    def __init__(self, part_sectors: int, hidden_sectors: int, volume_label: str = "MUPIX EFI"):
        self.part_sectors = part_sectors
        self.hidden_sectors = hidden_sectors
        self.volume_label = volume_label[:11].ljust(11, " ").encode("ascii")
        self.rsvd_sectors = 32
        self.num_fats = 2
        self.sec_per_clus = 1  # 512 B/cluster -> >= 65525 clusters at ~34+ MiB

        # Solve FAT size so fat_sectors * 128 >= num_clusters + 2.
        avail = part_sectors - self.rsvd_sectors
        # Each FAT entry covers 1 cluster (1 sector); 128 entries per FAT sector.
        # num_clusters + 2*fat_sectors = avail, fat_sectors = ceil((num_clusters + 2)/128)
        fat_sectors = (avail + 2 + 127) // (128 + self.num_fats) + 1
        while True:
            data_sectors = avail - self.num_fats * fat_sectors
            num_clusters = data_sectors // self.sec_per_clus
            if fat_sectors * 128 >= num_clusters + 2:
                break
            fat_sectors += 1

        if num_clusters < 65525:
            raise ValueError(
                f"Partition too small for strict FAT32 ({num_clusters} clusters < 65525). "
                "Use at least 36 MiB image size."
            )

        self.fat_sectors = fat_sectors
        self.num_clusters = num_clusters
        self.data_start_sec = self.rsvd_sectors + self.num_fats * self.fat_sectors
        self.clus_bytes = self.sec_per_clus * SECTOR_SIZE

        # FAT entries (index 0..num_clusters+1)
        self.fat = [0] * (num_clusters + 2)
        self.fat[0] = 0x0FFFFFF8
        self.fat[1] = 0x0FFFFFFF
        self.next_free = 2

        # Cluster payload storage: cluster_num -> bytearray (sized clus_bytes)
        self.clusters = {}

        # Root directory at cluster 2
        self.root_cluster = self._alloc_cluster()
        assert self.root_cluster == 2
        # Directory tree: path tuple -> {"cluster": int, "entries": list[bytes]}
        self.dirs = {(): {"cluster": self.root_cluster, "entries": [
            make_dirent(volume_label[:11].replace(" ", "") or "MUPIX", 0x08, 0, 0)
        ]}}

    def _alloc_cluster(self) -> int:
        if self.next_free >= self.num_clusters + 2:
            raise RuntimeError("FAT32 image out of free clusters")
        c = self.next_free
        self.next_free += 1
        self.fat[c] = 0x0FFFFFFF
        self.clusters[c] = bytearray(self.clus_bytes)
        return c

    def _alloc_chain(self, data: bytes) -> int:
        if len(data) == 0:
            return 0
        n = (len(data) + self.clus_bytes - 1) // self.clus_bytes
        first = self._alloc_cluster()
        prev = first
        for i in range(n):
            c = first if i == 0 else self._alloc_cluster()
            if i > 0:
                self.fat[prev] = c
                prev = c
            chunk = data[i * self.clus_bytes : (i + 1) * self.clus_bytes]
            self.clusters[c][: len(chunk)] = chunk
        self.fat[prev] = 0x0FFFFFFF
        return first

    def ensure_dir(self, parts: tuple) -> dict:
        if parts in self.dirs:
            return self.dirs[parts]
        parent_parts = parts[:-1]
        parent = self.ensure_dir(parent_parts)
        dir_cluster = self._alloc_cluster()
        parent["entries"].append(make_dirent(parts[-1], 0x10, dir_cluster, 0))
        parent_dotdot = 0 if parent_parts == () else parent["cluster"]
        self.dirs[parts] = {
            "cluster": dir_cluster,
            "entries": [
                make_dirent(".", 0x10, dir_cluster, 0),
                make_dirent("..", 0x10, parent_dotdot, 0),
            ],
        }
        return self.dirs[parts]

    def add_file(self, rel_path: str, content: bytes) -> None:
        norm = [p for p in rel_path.replace("\\", "/").split("/") if p]
        if not norm:
            raise ValueError(f"Invalid empty file path: {rel_path}")
        parent = self.ensure_dir(tuple(norm[:-1]))
        first_clus = self._alloc_chain(content)
        parent["entries"].append(make_dirent(norm[-1], 0x20, first_clus, len(content)))

    def _flush_directories(self) -> None:
        for info in self.dirs.values():
            raw = b"".join(info["entries"])
            first = info["cluster"]
            n = max(1, (len(raw) + self.clus_bytes - 1) // self.clus_bytes)
            prev = first
            for i in range(n):
                c = first if i == 0 else self._alloc_cluster()
                if i > 0:
                    self.fat[prev] = c
                    prev = c
                chunk = raw[i * self.clus_bytes : (i + 1) * self.clus_bytes]
                self.clusters[c] = bytearray(self.clus_bytes)
                self.clusters[c][: len(chunk)] = chunk
            self.fat[prev] = 0x0FFFFFFF

    def build_bpb(self) -> bytes:
        bpb = bytearray(SECTOR_SIZE)
        bpb[0:3] = b"\xEB\x58\x90"
        bpb[3:11] = b"MUPIX   "
        struct.pack_into("<H", bpb, 11, SECTOR_SIZE)       # BytsPerSec
        bpb[13] = self.sec_per_clus                          # SecPerClus
        struct.pack_into("<H", bpb, 14, self.rsvd_sectors)   # RsvdSecCnt
        bpb[16] = self.num_fats                              # NumFATs
        struct.pack_into("<H", bpb, 17, 0)                   # RootEntCnt
        struct.pack_into("<H", bpb, 19, 0)                   # TotSec16
        bpb[21] = 0xF8                                       # Media
        struct.pack_into("<H", bpb, 22, 0)                   # FATSz16
        struct.pack_into("<H", bpb, 24, 63)                  # SecPerTrk
        struct.pack_into("<H", bpb, 26, 255)                 # NumHeads
        struct.pack_into("<I", bpb, 28, self.hidden_sectors) # HiddSec
        struct.pack_into("<I", bpb, 32, self.part_sectors)   # TotSec32
        struct.pack_into("<I", bpb, 36, self.fat_sectors)    # FATSz32
        struct.pack_into("<H", bpb, 40, 0)                   # ExtFlags
        struct.pack_into("<H", bpb, 42, 0)                   # FSVer
        struct.pack_into("<I", bpb, 44, self.root_cluster)   # RootClus
        struct.pack_into("<H", bpb, 48, 1)                   # FSInfo
        struct.pack_into("<H", bpb, 50, 6)                   # BkBootSec
        bpb[64] = 0x80                                       # DrvNum
        bpb[66] = 0x29                                       # BootSig
        struct.pack_into("<I", bpb, 67, 0x4D555058)          # VolID ("MUPX")
        bpb[71:82] = self.volume_label                       # VolLab
        bpb[82:90] = b"FAT32   "                             # FilSysType
        bpb[510] = 0x55
        bpb[511] = 0xAA
        return bytes(bpb)

    def build_fsinfo(self) -> bytes:
        fsi = bytearray(SECTOR_SIZE)
        free_count = (self.num_clusters + 2) - self.next_free
        struct.pack_into("<I", fsi, 0, 0x41615252)
        struct.pack_into("<I", fsi, 484, 0x61417272)
        struct.pack_into("<I", fsi, 488, free_count)
        struct.pack_into("<I", fsi, 492, self.next_free)
        struct.pack_into("<I", fsi, 508, 0xAA550000)
        return bytes(fsi)

    def write_to_file(self, f, part_offset: int) -> None:
        self._flush_directories()

        bpb = self.build_bpb()
        fsi = self.build_fsinfo()

        # Primary BPB (LBA 0) + FSInfo (LBA 1)
        f.seek(part_offset)
        f.write(bpb)
        f.write(fsi)

        # Backup BPB (LBA 6) + FSInfo (LBA 7)
        f.seek(part_offset + 6 * SECTOR_SIZE)
        f.write(bpb)
        f.write(fsi)

        # Build FAT table bytes
        fat_bytes = bytearray(self.fat_sectors * SECTOR_SIZE)
        for idx, val in enumerate(self.fat):
            if val:
                struct.pack_into("<I", fat_bytes, idx * 4, val)

        for fat_idx in range(self.num_fats):
            fat_sec = self.rsvd_sectors + fat_idx * self.fat_sectors
            f.seek(part_offset + fat_sec * SECTOR_SIZE)
            f.write(fat_bytes)

        # Write populated clusters
        for c, payload in self.clusters.items():
            sec = self.data_start_sec + (c - 2) * self.sec_per_clus
            f.seek(part_offset + sec * SECTOR_SIZE)
            f.write(payload)


def build_protective_mbr(total_sectors: int) -> bytes:
    mbr = bytearray(SECTOR_SIZE)
    part_len = min(total_sectors - 1, 0xFFFFFFFF)
    # Entry 0 at offset 446: status=0, start CHS=0/0/2, type=0xEE, end CHS=FF/FF/FF
    struct.pack_into(
        "<BBBBBBBBII",
        mbr,
        446,
        0x00, 0x00, 0x02, 0x00,
        0xEE, 0xFF, 0xFF, 0xFF,
        1, part_len,
    )
    mbr[510] = 0x55
    mbr[511] = 0xAA
    return bytes(mbr)


def build_gpt_entries(first_lba: int, last_lba: int, part_guid: bytes) -> bytes:
    table = bytearray(GPT_ENTRIES * GPT_ENTRY_SIZE)
    name_utf16 = "MUPIX EFI".encode("utf-16le")
    struct.pack_into(
        "<16s16sQQQ",
        table,
        0,
        ESP_TYPE_GUID,
        part_guid,
        first_lba,
        last_lba,
        0,  # Attributes
    )
    table[56 : 56 + len(name_utf16)] = name_utf16
    return bytes(table)


def build_gpt_header(
    my_lba: int,
    alt_lba: int,
    first_usable: int,
    last_usable: int,
    disk_guid: bytes,
    part_entry_lba: int,
    entries_crc: int,
) -> bytes:
    hdr = bytearray(SECTOR_SIZE)
    struct.pack_into(
        "<8sIIIIQQQQ16sQIII",
        hdr,
        0,
        b"EFI PART",
        0x00010000,         # Revision 1.0
        92,                 # HeaderSize
        0,                  # HeaderCRC32 placeholder
        0,                  # Reserved
        my_lba,
        alt_lba,
        first_usable,
        last_usable,
        disk_guid,
        part_entry_lba,
        GPT_ENTRIES,
        GPT_ENTRY_SIZE,
        entries_crc,
    )
    struct.pack_into("<I", hdr, 16, crc32(bytes(hdr[:92])))
    return bytes(hdr)


def main() -> int:
    if len(sys.argv) < 4:
        print(
            "Usage: mk_uefi_img.py <out.img> <size_mb> <dest=src> ...",
            file=sys.stderr,
        )
        return 1

    out_path = sys.argv[1]
    size_mb = int(sys.argv[2])
    if size_mb < 38:
        print("Error: size_mb must be at least 38 for valid FAT32 ESP", file=sys.stderr)
        return 1

    total_sectors = (size_mb * 1024 * 1024) // SECTOR_SIZE
    first_usable = 2 + GPT_TABLE_SECTORS          # LBA 34
    last_usable = total_sectors - 1 - GPT_TABLE_SECTORS - 1
    esp_first = ESP_START_LBA
    esp_last = last_usable
    esp_sectors = esp_last - esp_first + 1

    fs = Fat32Builder(esp_sectors, hidden_sectors=esp_first, volume_label="MUPIX EFI")

    for spec in sys.argv[3:]:
        if "=" not in spec:
            print(f"Error: expected dest=src, got '{spec}'", file=sys.stderr)
            return 1
        dest, src = spec.split("=", 1)
        with open(src, "rb") as sf:
            data = sf.read()
        fs.add_file(dest, data)

    # Deterministic UUIDs derived from output basename for reproducible builds.
    disk_guid = uuid.uuid5(uuid.NAMESPACE_DNS, "mupix.os.amd64.disk").bytes_le
    part_guid = uuid.uuid5(uuid.NAMESPACE_DNS, "mupix.os.amd64.esp").bytes_le

    entries = build_gpt_entries(esp_first, esp_last, part_guid)
    entries_crc = crc32(entries)

    prim_hdr = build_gpt_header(
        my_lba=1,
        alt_lba=total_sectors - 1,
        first_usable=first_usable,
        last_usable=last_usable,
        disk_guid=disk_guid,
        part_entry_lba=2,
        entries_crc=entries_crc,
    )
    bak_hdr = build_gpt_header(
        my_lba=total_sectors - 1,
        alt_lba=1,
        first_usable=first_usable,
        last_usable=last_usable,
        disk_guid=disk_guid,
        part_entry_lba=total_sectors - 1 - GPT_TABLE_SECTORS,
        entries_crc=entries_crc,
    )
    mbr = build_protective_mbr(total_sectors)

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as f:
        f.truncate(total_sectors * SECTOR_SIZE)
        # Protective MBR + Primary GPT
        f.seek(0)
        f.write(mbr)
        f.write(prim_hdr)
        f.write(entries)
        # FAT32 EFI System Partition
        fs.write_to_file(f, esp_first * SECTOR_SIZE)
        # Backup GPT
        f.seek((total_sectors - 1 - GPT_TABLE_SECTORS) * SECTOR_SIZE)
        f.write(entries)
        f.write(bak_hdr)

    print(
        f"Created UEFI GPT+FAT32 image {out_path} ({size_mb} MiB, "
        f"ESP LBA {esp_first}..{esp_last}, {fs.num_clusters} FAT32 clusters)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
