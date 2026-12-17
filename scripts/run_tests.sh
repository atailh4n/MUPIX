#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Test runner script for MUPIX host-side tests

set -e

BUILD_DIR="build/tests"
mkdir -p "$BUILD_DIR"

echo "Building host-side tests..."

# Test 1: MUPIXFS (compiles the real kernel/fs/mupixfs.c)
echo "  Building test_mupixfs..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -Iarch/i386/include \
	tests/test_mupixfs.c kernel/fs/mupixfs.c -o "$BUILD_DIR/test_mupixfs"

# Test 2: ELF32
echo "  Building test_elf..."
clang -O2 -Wall -Wextra -std=c11 -I. tests/test_elf.c -o "$BUILD_DIR/test_elf"

# Test 3: libc string routines (compiles the real libc/src/string.c)
echo "  Building test_libc_string..."
clang -O2 -Wall -Wextra -std=c11 -fno-builtin -I. \
	-Dmemcpy=mupix_memcpy -Dmemcmp=mupix_memcmp -Dmemset=mupix_memset \
	-Dmemset_explicit=mupix_memset_explicit -Dstrlen=mupix_strlen \
	-Dstrcpy=mupix_strcpy -Dstrcmp=mupix_strcmp \
	-c libc/src/string.c -o "$BUILD_DIR/string_renamed.o"
clang -O2 -Wall -Wextra -std=c11 -I. -c tests/test_libc_string.c -o "$BUILD_DIR/test_libc_string.o"
clang "$BUILD_DIR/test_libc_string.o" "$BUILD_DIR/string_renamed.o" -o "$BUILD_DIR/test_libc_string"

# Test 4: PMM (compiles the real kernel/mm/pmm.c).
# The arch memory layout is faked (linker bounds + direct-map limit);
# console and panic are stubbed by the test.  Exercises boot accounting,
# reservation, OOM-as-zero, free validation (unaligned/range/double),
# contiguous runs, managed_base offset and performance measurement.
echo "  Building test_pmm..."
clang -O2 -Wall -Wextra -std=c11 -I. -Itests/fakes -Ikernel/include -Iarch/i386/include \
	tests/test_pmm.c kernel/mm/pmm.c -o "$BUILD_DIR/test_pmm"

# Test 4b: kernel heap allocator (compiles the real kernel/mm/kmalloc.c).
# The fake arch memory layout is an identity direct map and the fake PMM
# hands out a static 64 KiB page-aligned heap.  Exercises alignment and
# overflow, splitting/coalescing, OOM-as-NULL, kmalloc_fatal and
# invalid/double-free detection.
echo "  Building test_kmalloc..."
clang -O2 -Wall -Wextra -std=c11 -I. -Itests/fakes -Ikernel/include -Iarch/i386/include \
	tests/test_kmalloc.c kernel/mm/kmalloc.c -o "$BUILD_DIR/test_kmalloc"

# Test 5: object manager (compiles the real kernel/object/object.c)
# Host-side test: uses the host libc headers, so libc/include is not on the
# include path (it would shadow the host's stdio.h/stdlib.h). The kernel
# build still compiles object.c against libc/include. object.c takes the
# namespace spinlock, whose header lives in the i386 tree (its irqsave path
# is a documented no-op on x86-64 hosts).
echo "  Building test_object..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -Iarch/i386/include tests/test_object.c kernel/object/object.c -o "$BUILD_DIR/test_object"

# Test 6: block layer (compiles the real kernel/block/block.c)
echo "  Building test_block..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_block.c kernel/block/block.c -o "$BUILD_DIR/test_block"

# Test 7: FAT32 core (compiles the real kernel/fs/fat32.c and the block layer)
echo "  Building test_fat32..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_fat32.c kernel/fs/fat32.c kernel/block/block.c -o "$BUILD_DIR/test_fat32"

# Test 8: VFS core (compiles the real kernel/fs/vfs.c against a RAM FS)
echo "  Building test_vfs..."
# vfs.c includes kernel/sched.h (for the current task's uid/gid), which pulls
# arch/idt.h; the test provides a sched_get_current() stub.
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -Iarch/i386/include tests/test_vfs.c kernel/fs/vfs.c -o "$BUILD_DIR/test_vfs"

# Test 9: ACPI \_S5 AML parser (pure function, no arch dependencies)
echo "  Building test_acpi_aml..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_acpi_aml.c kernel/acpi/acpi_aml.c -o "$BUILD_DIR/test_acpi_aml"

# Test 10: MADT parser (pure function, no arch dependencies)
echo "  Building test_acpi_madt..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_acpi_madt.c kernel/acpi/acpi_madt.c -o "$BUILD_DIR/test_acpi_madt"

# Test 11: FDT parser (compiles the real kernel/fdt/fdt.c)
echo "  Building test_fdt..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_fdt.c kernel/fdt/fdt.c -o "$BUILD_DIR/test_fdt"

# Test 12: kernel CSPRNG (compiles the real kernel/random/random.c).
# The spinlock header comes from the i386 tree (its irqsave path is a
# documented no-op in host builds); the arch entropy hook and the kernel
# symbols random_init() uses are stubbed by the test.
echo "  Building test_random..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -Iarch/i386/include tests/test_random.c kernel/random/random.c -o "$BUILD_DIR/test_random"

# Test 13: errno mappings (compiles the real kernel/syscall/errno.c).# errno_map.h includes the subsystem headers; vfs.h pulls arch/spinlock.h,
# so the i386 include path is needed for that header only.  The test links
# no arch code: the mappings are pure functions.
echo "  Building test_errno..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -Iarch/i386/include tests/test_errno.c kernel/syscall/errno.c -o "$BUILD_DIR/test_errno"

# Test 14: per-task VMA list (compiles the real kernel/mm/vma.c).
# vma.c only needs kmalloc/kfree, which the test maps onto the host
# allocator; no arch headers are involved.
echo "  Building test_vma..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_vma.c kernel/mm/vma.c -o "$BUILD_DIR/test_vma"

# Test 15: pipe ring helpers (the real inline helpers in kernel/pipe.h).
# The ring is pure index arithmetic; the blocking/end-accounting half in
# kernel/ipc/pipe.c is covered by the in-kernel A1 test.
echo "  Building test_pipe..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_pipe.c -o "$BUILD_DIR/test_pipe"

# Test 16: shell parser (compiles the real user/shell/parse.c).
# The parser is pure: expansion is driven by stub callbacks.
echo "  Building test_shell_parse..."
clang -O2 -Wall -Wextra -std=c11 -I. -Iuser/shell tests/test_shell_parse.c user/shell/parse.c -o "$BUILD_DIR/test_shell_parse"

# Test 17: uname(2) payload layout (header-only kernel/include/kernel/utsname.h).
# The six 65-byte fields and the truncation rules are pure functions.
echo "  Building test_utsname..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_utsname.c -o "$BUILD_DIR/test_utsname"

# Test 18: framebuffer helpers (compiles the real kernel/drivers/fb.c).
# Only the pure functions are exercised: fb_pixel_offset() and
# fb_convert_color() decide geometry and colour without touching video
# memory, and the font table is linked because fb.c references it.
echo "  Building test_fb..."
# The font header is public (libc/include), so add it after the host dirs
# (-idirafter) to keep the host's stdio/string.
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -idirafter libc/include \
	tests/test_fb.c kernel/drivers/fb.c libc/src/font8x8.c -o "$BUILD_DIR/test_fb"

# Test 19: PCI helpers (header-only pure functions in kernel/pci.h and the
# arch headers): ECAM offsets with bounds, BAR size decoding, the MMIO
# window allocator, the x86 mechanism-#1 config address encoding, BAR
# address validation and range overlap.  No arch code is linked.
echo "  Building test_pci..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -Iarch/riscv64/include tests/test_pci.c -o "$BUILD_DIR/test_pci"

# Test 20: display protocol packing and the pure user drawing helpers.
# -idirafter keeps the host's stdio/string while making the public font
# header reachable.
echo "  Building test_disp_draw..."
clang -O2 -Wall -Wextra -std=c11 -I. -Iuser/displib -idirafter libc/include \
	tests/test_disp_draw.c user/displib/disp_draw.c libc/src/font8x8.c \
	-o "$BUILD_DIR/test_disp_draw"

# Test 21: DAG core (compiles the real kernel/dag/dag.c).
# Pure fixed-size graph bookkeeping: no arch headers, no kernel symbols.
echo "  Building test_dag..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_dag.c kernel/dag/dag.c -o "$BUILD_DIR/test_dag"

# Test 22: clone(2) flag validation (header-only pure function in
# kernel/process.h).  process.h includes fd.h/vfs.h, whose spinlock header
# lives in the i386 tree; no arch code is linked.
echo "  Building test_clone_flags..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -Iarch/i386/include tests/test_clone_flags.c -o "$BUILD_DIR/test_clone_flags"

# Test 23: time conversion helpers (compiles the real
# kernel/time/time_math.c).  Pure arithmetic on the ABI structs: layout,
# clock id mapping, validation, round-up to ticks, overflow and remainder.
echo "  Building test_time..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_time.c kernel/time/time_math.c -o "$BUILD_DIR/test_time"

# Test 24: network stack (compiles the real kernel/net/*.c).
# Synthetic Ethernet frames through a fake netdev: checksums, header
# parse/build, ARP cache and replies, IPv4 validation, ICMP echo and ping,
# UDP checksum/header validation and the DNS message code/resolver.
echo "  Building test_net..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_net.c \
	kernel/net/net.c kernel/net/ethernet.c kernel/net/arp.c \
	kernel/net/ipv4.c kernel/net/icmp.c kernel/net/udp.c \
	kernel/net/tcp.c kernel/net/dns.c -o "$BUILD_DIR/test_net"

# Test 25: evdev keycode -> console byte mapping (compiles the real
# kernel/input/keymap.c).  Pure function: no arch headers, no kernel symbols.
echo "  Building test_input..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_input.c kernel/input/keymap.c -o "$BUILD_DIR/test_input"

# Test 26: partition-table scanner (compiles the real
# kernel/block/partition.c and the block layer).  In-memory disk images:
# MBR primaries and extended chain, GPT with CRC, superfloppy, zeroed disk.
echo "  Building test_partition..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_partition.c \
	kernel/block/partition.c kernel/block/block.c -o "$BUILD_DIR/test_partition"

# Test 27: device capability helpers (header-only pure functions in
# kernel/device.h): the user/device MMIO area check and the I/O port range
# check.  The object/mapping half is exercised by user/devtest in QEMU.
echo "  Building test_device..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_device.c -o "$BUILD_DIR/test_device"

# Test 28: kernel-side block-server client (compiles the real
# kernel/block/block_ipc.c and the block layer).  The transport callback is
# faked, playing the server over an in-memory disk: request packing, reply
# validation, error mapping and counters are the real code.
# -idirafter keeps the host headers while making the public protocol header
# (libc/include/block_ipc.h) reachable.
echo "  Building test_block_ipc..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -idirafter libc/include \
	tests/test_block_ipc.c kernel/block/block_ipc.c kernel/block/block.c \
	-o "$BUILD_DIR/test_block_ipc"

# Test 29: process comm names (the pure helper in kernel/process.h that
# stores an executable basename for ps).  process.h includes fd.h/vfs.h,
# whose spinlock header lives in the i386 tree; no arch code is linked.
echo "  Building test_comm..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -Iarch/i386/include tests/test_comm.c -o "$BUILD_DIR/test_comm"

# Test 30: libc stdio line buffering (compiles the real libc/src/stdio.c).
# stdio.c is compiled with its entry points renamed to test_* and write(2)
# to test_write, so the host libc cannot satisfy or inline the calls; the
# test declares them itself and captures what the library emits: one whole
# line per write, the newline included, partial lines only at exit.
echo "  Building test_stdio..."
clang -O2 -Wall -Wextra -std=c11 -fno-builtin -I. \
	-Dwrite=test_write -Dprintf=test_printf -Dputchar=test_putchar -Dputs=test_puts \
	-c libc/src/stdio.c -o "$BUILD_DIR/stdio_renamed.o"
clang -O2 -Wall -Wextra -std=c11 -I. -c tests/test_stdio.c -o "$BUILD_DIR/test_stdio.o"
clang "$BUILD_DIR/test_stdio.o" "$BUILD_DIR/stdio_renamed.o" -o "$BUILD_DIR/test_stdio"

# Test 31: boot memory-map normalization (compiles the real
# kernel/mm/memmap.c).  Pure range arithmetic: empty/inverted ranges,
# sorting, adjacent/overlapping/contained ranges and duplicates.
echo "  Building test_memmap..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include tests/test_memmap.c \
	kernel/mm/memmap.c -o "$BUILD_DIR/test_memmap"

echo ""
echo "Running tests..."
echo "================"

FAILED=0

run_test() {
    local name=$1
    local binary=$2
    echo ""
    echo "Running $name..."
    if "$binary"; then
        echo "$name: PASSED"
    else
        echo "$name: FAILED"
        FAILED=1
    fi
}

run_test "MUPIXFS" "$BUILD_DIR/test_mupixfs"
run_test "ELF32" "$BUILD_DIR/test_elf"
run_test "libc string" "$BUILD_DIR/test_libc_string"
run_test "PMM" "$BUILD_DIR/test_pmm"
run_test "kmalloc" "$BUILD_DIR/test_kmalloc"
run_test "Object manager" "$BUILD_DIR/test_object"
run_test "Block layer" "$BUILD_DIR/test_block"
run_test "FAT32" "$BUILD_DIR/test_fat32"
run_test "VFS" "$BUILD_DIR/test_vfs"
run_test "ACPI AML" "$BUILD_DIR/test_acpi_aml"
run_test "ACPI MADT" "$BUILD_DIR/test_acpi_madt"
run_test "FDT" "$BUILD_DIR/test_fdt"
run_test "CSPRNG" "$BUILD_DIR/test_random"
run_test "errno mappings" "$BUILD_DIR/test_errno"
run_test "VMA" "$BUILD_DIR/test_vma"
run_test "pipe ring" "$BUILD_DIR/test_pipe"
run_test "shell parser" "$BUILD_DIR/test_shell_parse"
run_test "uname payload" "$BUILD_DIR/test_utsname"
run_test "framebuffer helpers" "$BUILD_DIR/test_fb"
run_test "PCI helpers" "$BUILD_DIR/test_pci"
run_test "display helpers" "$BUILD_DIR/test_disp_draw"
run_test "DAG core" "$BUILD_DIR/test_dag"
run_test "clone flags" "$BUILD_DIR/test_clone_flags"
run_test "time helpers" "$BUILD_DIR/test_time"
run_test "network stack" "$BUILD_DIR/test_net"
run_test "input keymap" "$BUILD_DIR/test_input"
run_test "partition scanner" "$BUILD_DIR/test_partition"
run_test "device helpers" "$BUILD_DIR/test_device"
run_test "block server client" "$BUILD_DIR/test_block_ipc"
run_test "comm names" "$BUILD_DIR/test_comm"
run_test "stdio line buffering" "$BUILD_DIR/test_stdio"
run_test "memmap merge" "$BUILD_DIR/test_memmap"

echo ""
echo "================"
if [ $FAILED -eq 0 ]; then
    echo "All tests PASSED"
    exit 0
else
    echo "Some tests FAILED"
    exit 1
fi