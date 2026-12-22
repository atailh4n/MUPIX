#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 MUPIX Contributors
# Test runner script for MUPIX host-side tests

set -e

BUILD_DIR="${BUILD_DIR:-build}/tests"
mkdir -p "$BUILD_DIR"

echo "Building host-side tests..."

# Test 1: MUPIXFS (compiles the real kernel/fs/mupixfs.c)
echo "  Building test_mupixfs..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include \
	-idirafter libc/include \
	tests/test_mupixfs.c kernel/fs/mupixfs.c libc/src/security.c \
	-o "$BUILD_DIR/test_mupixfs"

# Test 2: ELF32
echo "  Building test_elf..."
clang -O2 -Wall -Wextra -std=c11 -I. tests/test_elf.c -o "$BUILD_DIR/test_elf" -idirafter libc/include

# Test 3: shared string routines (compiles libc/src/string.c)
echo "  Building test_libc_string..."
clang -O2 -Wall -Wextra -std=c11 -fno-builtin -I. -idirafter libc/include \
	-Dmemcpy=mupix_memcpy -Dmemcmp=mupix_memcmp -Dmemset=mupix_memset \
	-Dmemset_explicit=mupix_memset_explicit -Dstrlen=mupix_strlen \
	-Dstrcpy=mupix_strcpy -Dstrcmp=mupix_strcmp \
	-c libc/src/string.c -o "$BUILD_DIR/string_renamed.o"
clang -O2 -Wall -Wextra -std=c11 -I. -c tests/test_libc_string.c -o "$BUILD_DIR/test_libc_string.o" -idirafter libc/include
clang "$BUILD_DIR/test_libc_string.o" "$BUILD_DIR/string_renamed.o" -o "$BUILD_DIR/test_libc_string" -idirafter libc/include

# Test 4: PMM (compiles the real kernel/mm/pmm.c).
# The arch memory layout is faked (linker bounds + direct-map limit);
# console and panic are stubbed by the test.  Exercises boot accounting,
# reservation, OOM-as-zero, free validation (unaligned/range/double),
# contiguous runs, managed_base offset and performance measurement.
echo "  Building test_pmm..."
clang -O2 -Wall -Wextra -std=c11 -I. -Itests/fakes -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include \
	tests/test_pmm.c kernel/mm/pmm.c -o "$BUILD_DIR/test_pmm"
if [[ $(getconf LONG_BIT) == 64 ]]; then
	clang -O2 -Wall -Wextra -std=c11 -I. -Itests/fakes -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include \
		-DTEST_WIDE_PMM -DPMM_SELF_CHECK=1 tests/test_pmm.c kernel/mm/pmm.c -o "$BUILD_DIR/test_pmm_wide"
fi
if [[ $(uname -sm) == "Linux x86_64" ]]; then
	clang -O2 -Wall -Wextra -no-pie -Wl,-z,noexecstack -Ilibs -Ikernel/include -Iarch/amd64/include -idirafter libc/include \
		tests/test_amd64_usercopy.c arch/amd64/boot/usercopy.S -o "$BUILD_DIR/test_amd64_usercopy"
fi

# Test 4b: kernel heap allocator (compiles the real kernel/mm/kmalloc.c).
# The fake arch memory layout is an identity direct map and the fake PMM
# hands out a static 64 KiB page-aligned heap.  Exercises alignment and
# overflow, splitting/coalescing, OOM-as-NULL, kmalloc_fatal and
# invalid/double-free detection.
echo "  Building test_kmalloc..."
clang -O2 -Wall -Wextra -std=c11 -I. -Itests/fakes -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include \
	tests/test_kmalloc.c kernel/mm/kmalloc.c -o "$BUILD_DIR/test_kmalloc"

# Test 5: object manager (compiles the real kernel/object/object.c)
# Use the host's C headers for this test. object.c takes the
# namespace spinlock, whose header lives in the i386 tree (its irqsave path
# is a documented no-op on x86-64 hosts).
echo "  Building test_object..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include tests/test_object.c kernel/object/object.c libc/src/security.c -o "$BUILD_DIR/test_object"

# Test 6: block layer (compiles the real libs/libblock/block.c)
echo "  Building test_block..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs tests/test_block.c libs/libblock/block.c -o "$BUILD_DIR/test_block" -idirafter libc/include

# Test 7: FAT32 core (compiles the real libs/libfat32/fat32.c and the block layer)
echo "  Building test_fat32..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs tests/test_fat32.c libs/libfat32/fat32.c libs/libblock/block.c -o "$BUILD_DIR/test_fat32" -idirafter libc/include

# Test 7b: FAT32 boot-sector probe (plan 0.10-03 B5).  Compiles the real
# fat32.c and feeds fat32_probe_bpb() malformed BPB vectors.
echo "  Building test_fsprobe..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs tests/test_fsprobe.c libs/libfat32/fat32.c libs/libblock/block.c -o "$BUILD_DIR/test_fsprobe" -idirafter libc/include

# Test 8: VFS core (compiles the real kernel/fs/vfs.c against a RAM FS)
echo "  Building test_vfs..."
# vfs.c includes kernel/sched.h (for the current task's uid/gid), which pulls
# arch/idt.h; the test provides a sched_get_current() stub.
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include tests/test_vfs.c kernel/fs/vfs.c kernel/security/cred.c kernel/utility/kstat.c libc/src/security.c -o "$BUILD_DIR/test_vfs"

# Test 8b: mount tree (plan 0.10-02 V1).  Compiles the real vfs.c and checks
# mount ids/st_dev, nested traversal, ".." at a mount root, the 16-mount
# depth limit, cross-mount EXDEV and the unmount/table rules.
echo "  Building test_mount..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include tests/test_mount.c kernel/fs/vfs.c kernel/security/cred.c kernel/utility/kstat.c libc/src/security.c -o "$BUILD_DIR/test_mount"

# Test 8b2: information-class ABI and policy (plan 0.10-02 V6).  Compiles
# the same pure helpers the kernel runs: record layout, VFS_PATH_MAX, the
# authority matrix and the SYS_QUERY_ALL visibility filter.
echo "  Building test_query..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include tests/test_query.c -o "$BUILD_DIR/test_query"

# Test 8c: provider framework (plan 0.10-02 V2).  Compiles the real vfs.c
# against a fake provider: VFS-side security checks, mandatory security(),
# ACL reference ownership and concurrent setattr/security/ACL stress with a
# deadlock watchdog.  MUPIX_KERNEL makes libsec count ACLs through kstat.
echo "  Building test_provider..."
clang -O2 -Wall -Wextra -std=c11 -pthread -DMUPIX_KERNEL=1 -I. -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include tests/test_provider.c kernel/fs/vfs.c kernel/security/cred.c kernel/utility/kstat.c libc/src/security.c -o "$BUILD_DIR/test_provider"

# Test 9: ACPI \_S5 AML parser (pure function, no arch dependencies)
echo "  Building test_acpi_aml..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_acpi_aml.c kernel/acpi/acpi_aml.c -o "$BUILD_DIR/test_acpi_aml" -idirafter libc/include

# Test 10: MADT parser (pure function, no arch dependencies)
echo "  Building test_acpi_madt..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_acpi_madt.c kernel/acpi/acpi_madt.c -o "$BUILD_DIR/test_acpi_madt" -idirafter libc/include

# Test 11: FDT parser (compiles the real kernel/fdt/fdt.c)
echo "  Building test_fdt..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_fdt.c kernel/fdt/fdt.c -o "$BUILD_DIR/test_fdt" -idirafter libc/include

# Test 12: kernel CSPRNG (compiles the real kernel/random/random.c).
# The spinlock header comes from the i386 tree (its irqsave path is a
# documented no-op in host builds); the arch entropy hook and the kernel
# symbols random_init() uses are stubbed by the test.
echo "  Building test_random..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include tests/test_random.c kernel/random/random.c -o "$BUILD_DIR/test_random" -idirafter libc/include

# Test 13: errno mappings (compiles the real kernel/syscall/errno.c).# errno_map.h includes the subsystem headers; vfs.h pulls arch/spinlock.h,
# so the i386 include path is needed for that header only.  The test links
# no arch code: the mappings are pure functions.
echo "  Building test_errno..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include -idirafter libc/include tests/test_errno.c kernel/syscall/errno.c -o "$BUILD_DIR/test_errno"

# Test 14: per-task VMA list (compiles the real kernel/mm/vma.c).
# vma.c only needs kmalloc/kfree, which the test maps onto the host
# allocator; no arch headers are involved.
echo "  Building test_vma..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_vma.c kernel/mm/vma.c -o "$BUILD_DIR/test_vma" -idirafter libc/include

# Test 15: pipe ring helpers (the real inline helpers in kernel/pipe.h).
# The ring is pure index arithmetic; the blocking/end-accounting half in
# kernel/ipc/pipe.c is covered by the in-kernel A1 test.
echo "  Building test_pipe..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_pipe.c -o "$BUILD_DIR/test_pipe" -idirafter libc/include

# Test 16: shell parser (compiles the real user/shell/parse.c).
# The parser is pure: expansion is driven by stub callbacks.
echo "  Building test_shell_parse..."
clang -O2 -Wall -Wextra -std=c11 -I. -Iuser/shell tests/test_shell_parse.c user/shell/parse.c -o "$BUILD_DIR/test_shell_parse" -idirafter libc/include

# Test 17: uname(2) payload layout (header-only kernel/include/kernel/utsname.h).
# The six 65-byte fields and the truncation rules are pure functions.
echo "  Building test_utsname..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_utsname.c -o "$BUILD_DIR/test_utsname" -idirafter libc/include

# Test 18: framebuffer helpers (compiles the real kernel/drivers/fb.c).
# Only the pure functions are exercised: fb_pixel_offset() and
# fb_convert_color() decide geometry and colour without touching video
# memory, and the font table is linked because fb.c references it.
echo "  Building test_fb..."
# Search libc for the font header after the host directories
# (-idirafter) to keep the host's stdio/string.
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_fb.c kernel/drivers/fb.c libc/src/font8x8.c -o "$BUILD_DIR/test_fb"

# Test 19: PCI helpers (header-only pure functions in kernel/pci.h and the
# arch headers): ECAM offsets with bounds, BAR size decoding, the MMIO
# window allocator, the x86 mechanism-#1 config address encoding, BAR
# address validation and range overlap.  No arch code is linked.
echo "  Building test_pci..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/riscv64/include tests/test_pci.c -o "$BUILD_DIR/test_pci" -idirafter libc/include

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
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_dag.c kernel/dag/dag.c -o "$BUILD_DIR/test_dag" -idirafter libc/include

# Test 22: clone(2) flag validation (header-only pure function in
# kernel/process.h).  process.h includes fd.h/vfs.h, whose spinlock header
# lives in the i386 tree; no arch code is linked.
echo "  Building test_clone_flags..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include tests/test_clone_flags.c -o "$BUILD_DIR/test_clone_flags" -idirafter libc/include

# Test 22b: signal core (plan 00 S1).  Compiles the real
# kernel/process/signal.c and the pure helpers of kernel/signal.h: pending
# merge, mask, deterministic selection, default actions, DFL/IGN/handler,
# group stop/continue, fork/exec lifecycle and wait encoding.
echo "  Building test_signal_core..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_signal_core.c kernel/process/signal.c \
	-o "$BUILD_DIR/test_signal_core"

# Test 22c: signal frames and encodings (plan 00 S2).  Checks the three
# arch frame layouts (sizes and field offsets the sigreturn stubs depend
# on), the mask/signum helpers and the disposition lifecycle, including
# the kernel's user sigaction ABI struct.
echo "  Building test_signal_frame..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_signal_frame.c kernel/process/signal.c \
	-o "$BUILD_DIR/test_signal_frame"

# Test 23: time conversion helpers (compiles the real
# kernel/time/time_math.c).  Pure arithmetic on the ABI structs: layout,
# clock id mapping, validation, round-up to ticks, overflow and remainder.
echo "  Building test_time..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_time.c kernel/time/time_math.c -o "$BUILD_DIR/test_time" -idirafter libc/include

# Test 24: network stack (compiles the real libs/libnet/*.c).
# Synthetic Ethernet frames through a fake netdev: checksums, header
# parse/build, ARP cache and replies, IPv4 validation, ICMP echo and ping,
# UDP checksum/header validation and the DNS message code/resolver.
echo "  Building test_net..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs tests/test_net.c -idirafter libc/include \
	libs/libnet/net.c libs/libnet/ethernet.c libs/libnet/arp.c \
	libs/libnet/ipv4.c libs/libnet/icmp.c libs/libnet/udp.c \
	libs/libnet/tcp.c libs/libnet/dns.c -o "$BUILD_DIR/test_net"

# Test 25: evdev keycode -> console byte mapping (compiles the real
# kernel/input/keymap.c).  Pure function: no arch headers, no kernel symbols.
echo "  Building test_input..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_input.c kernel/input/keymap.c -o "$BUILD_DIR/test_input" -idirafter libc/include

# Test 26: partition-table scanner (compiles the real
# libs/libblock/partition.c and the block layer — zero kernel headers).
# In-memory disk images: MBR primaries and extended chain, GPT with CRC,
# superfloppy, zeroed disk.
echo "  Building test_partition..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs tests/test_partition.c -idirafter libc/include \
	libs/libblock/partition.c libs/libblock/block.c -o "$BUILD_DIR/test_partition"

# Test 27: device capability helpers (header-only pure functions in
# kernel/device.h): the user/device MMIO area check and the I/O port range
# check.  The object/mapping half is exercised by user/devtest in QEMU.
echo "  Building test_device..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_device.c -o "$BUILD_DIR/test_device" -idirafter libc/include

# Test 28: userspace filesystem stack (0.9-C: compiles the REAL
# user/fssrv/fssrv_core.c, libc/src/fsclient.c, libs/libfat32/fat32.c,
# libs/libblock/block.c and libs/libblock/partition.c with zero kernel headers).
# Exercises MBR/EBR/GPT/superfloppy/corrupt partition tables, RO & DAC,
# custom mounts, POSIX dup/fork/execve/getdents64, server crash & no-retry write.
echo "  Building test_userspace_fs..."
MUPIX_FS_FLAGS="-O2 -Wall -Wextra -std=c11 -fno-builtin -nostdlibinc -DFSCLIENT_HOST_TEST -Dgetpid=mupix_getpid -Dgetuid=mupix_getuid -Dgetgid=mupix_getgid -Dmmap=mupix_mmap -Dmunmap=mupix_munmap -Ilibc/include -Ilibs -Iuser/fssrv"
clang $MUPIX_FS_FLAGS -c user/fssrv/fssrv_core.c -o "$BUILD_DIR/ufs_fssrv_core.o" -idirafter libc/include
clang $MUPIX_FS_FLAGS -c libc/src/fsclient.c -o "$BUILD_DIR/ufs_fsclient.o" -idirafter libc/include
clang $MUPIX_FS_FLAGS -c libs/libfat32/fat32.c -o "$BUILD_DIR/ufs_fat32.o" -idirafter libc/include
clang $MUPIX_FS_FLAGS -c libs/libblock/block.c -o "$BUILD_DIR/ufs_block.o" -idirafter libc/include
clang $MUPIX_FS_FLAGS -c libs/libblock/partition.c -o "$BUILD_DIR/ufs_partition.o" -idirafter libc/include
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Iuser/fssrv -idirafter libc/include \
	-c tests/test_userspace_fs.c -o "$BUILD_DIR/test_userspace_fs.o"
clang "$BUILD_DIR/test_userspace_fs.o" "$BUILD_DIR/ufs_fssrv_core.o" -idirafter libc/include \
	"$BUILD_DIR/ufs_fsclient.o" "$BUILD_DIR/ufs_fat32.o" \
	"$BUILD_DIR/ufs_block.o" "$BUILD_DIR/ufs_partition.o" \
	libc/src/security.c \
	-o "$BUILD_DIR/test_userspace_fs"

# Test 29: process comm names (the pure helper in kernel/process.h that
# stores an executable basename for ps).  process.h includes fd.h/vfs.h,
# whose spinlock header lives in the i386 tree; no arch code is linked.
echo "  Building test_comm..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -Iarch/i386/include tests/test_comm.c -o "$BUILD_DIR/test_comm" -idirafter libc/include

# Test 30: libc stdio line buffering (compiles the real libc/src/stdio.c).
# stdio.c is compiled with its entry points renamed to test_* and write(2)
# to test_write, so the host libc cannot satisfy or inline the calls; the
# test declares them itself and captures what the library emits: one whole
# line per write, the newline included, partial lines only at exit.
echo "  Building test_stdio..."
clang -O2 -Wall -Wextra -std=c11 -fno-builtin -I. -idirafter libc/include \
	-Dwrite=test_write -Dprintf=test_printf -Dputchar=test_putchar -Dputs=test_puts \
	-c libc/src/stdio.c -o "$BUILD_DIR/stdio_renamed.o"
clang -O2 -Wall -Wextra -std=c11 -I. -c tests/test_stdio.c -o "$BUILD_DIR/test_stdio.o" -idirafter libc/include
clang "$BUILD_DIR/test_stdio.o" "$BUILD_DIR/stdio_renamed.o" -o "$BUILD_DIR/test_stdio" -idirafter libc/include

# Test 31: boot memory-map normalization (compiles the real
# kernel/mm/memmap.c).  Pure range arithmetic: empty/inverted ranges,
# sorting, adjacent/overlapping/contained ranges and duplicates.
echo "  Building test_memmap..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include tests/test_memmap.c -idirafter libc/include \
	kernel/mm/memmap.c -o "$BUILD_DIR/test_memmap"

# Test 31b: boot argument parser (plan 0.10-03 B1).  Compiles the real
# kernel/boot/bootargs.c; the console is stubbed so the rejection,
# duplicate and truncation diagnostics can be checked as text.  Covers
# the raw/key/value/token bounds, malformed tokens, duplicate keys,
# values containing '=' and argv construction.
echo "  Building test_bootargs..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ikernel/include -idirafter libc/include \
	tests/test_bootargs.c kernel/boot/bootargs.c -o "$BUILD_DIR/test_bootargs"

# Test 32: user-space heap allocator (compiles the real libc/src/heap.c
# against a simulated brk() arena).
echo "  Building test_libc_heap..."
clang -O2 -Wall -Wextra -std=c11 -fno-builtin -I. -idirafter libc/include \
	-include tests/fakes/heap_host.h \
	-c libc/src/heap.c -o "$BUILD_DIR/heap_renamed.o"
clang -O2 -Wall -Wextra -std=c11 -I. -c tests/test_libc_heap.c -o "$BUILD_DIR/test_libc_heap.o" -idirafter libc/include
clang "$BUILD_DIR/test_libc_heap.o" "$BUILD_DIR/heap_renamed.o" -o "$BUILD_DIR/test_libc_heap" -idirafter libc/include

# Test 33: IPC v2 core (compiles the real kernel/ipc/ipc.c, object.c, registry.c,
# time_math.c and errno.c against a pthread-backed multi-threaded scheduler and
# real object_handle_table_t).  Exercises granular rights, service_open RECV
# protection, concurrent multi-client cap transfer, FD close+reuse pinning,
# EMFILE/EFAULT rollback, monotonic timeout, cancel-vs-reply race, server death
# (-EPIPE + republish) and in-flight RECV endpoint handoff.
echo "  Building test_ipc_v2..."
clang -O2 -Wall -Wextra -std=c11 -Ilibc/include -c user/init/registry.c -o "$BUILD_DIR/registry.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -I. -Itests/fakes/ipc_host -Ilibs -Ikernel/include -idirafter libc/include \
	-idirafter libc/include tests/test_ipc_v2.c kernel/ipc/ipc.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	"$BUILD_DIR/registry.o" kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_ipc_v2"

# Test 34: Service Manager core (compiles the real user/init/svcmgr.c).
# Uses -idirafter libc/include so the host stdio/string stay intact while
# <svc_ipc.h> is reachable.  Tests profile parsing (default + headless),
# cycle & missing-dep isolation, boot dependency order, shell session
# isolation, exec vs ready-timeout diagnostics, stale-generation READY
# rejection, reverse-order stop + SIGKILL escalation, crash propagation,
# restart budgets and zero FD leaks.
echo "  Building test_svcmgr..."
clang -O2 -Wall -Wextra -std=c11 -I. -idirafter libc/include \
	tests/test_svcmgr.c user/init/svcmgr.c -o "$BUILD_DIR/test_svcmgr"

# Test 34b: shutdown coordinator core (plan 0.10-03 B6d).  Compiles the
# real user/init/shutdown.c with SHUTDOWN_HOST_TEST against a fake ops
# vtable: phase order (sync before every service stop), sync/flush EIO
# abort and --force, unmount EBUSY vs EIO, stop timeout, quarantine,
# arch_power failure and the total budget.
echo "  Building test_shutdown..."
clang -O2 -Wall -Wextra -std=c11 -DSHUTDOWN_HOST_TEST -I. -Iuser/init -idirafter libc/include \
	tests/test_shutdown.c user/init/shutdown.c -o "$BUILD_DIR/test_shutdown"

# Test 35: Dynamic Device Manager (compiles the real kernel/device/device.c,
# kernel/object/object.c, kernel/mm/vma.c and kernel/syscall/errno.c).
# Exercises two identical devices separated by (dev_id, bus_addr), single-owner
# claim across kernel and user drivers (-EBUSY), hot-unplug + slot reuse at
# dev_gen+1, stale generation handle rejection (-ENODEV), immediate MMIO VMA
# unmap on release, crash auto-release, event ring overflow (-ERANGE) resync
# and exact zero-leak kmalloc accounting.
echo "  Building test_device_mgr..."
clang -O2 -Wall -Wextra -std=c11 -I. -Itests/fakes/ipc_host -Ilibs -Ikernel/include -idirafter libc/include \
	-idirafter libc/include \
	tests/test_device_mgr.c kernel/device/device.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/syscall/errno.c -o "$BUILD_DIR/test_device_mgr"

# Test 36: Driver Manager & Device Matching (compiles the real
# user/drvmgr/drvmgr_core.c against the real kernel/device/device.c,
# kernel/object/object.c, kernel/mm/vma.c and kernel/syscall/errno.c).
# Covers 128B driver ABI, profiles/drivers.conf parsing, exact-id > vendor >
# class > kind precedence, priority tie-break, ambiguity refusal, SDK/transport
# filtering, 100-round pthread concurrent device_claim race, dual identical
# disks, crash isolation, partial-init rollback, -ERANGE resync and zero leaks.
echo "  Building test_drvmgr..."
clang -O2 -Wall -Wextra -std=c11 -I. -idirafter libc/include \
	-c user/drvmgr/drvmgr_core.c -o "$BUILD_DIR/drvmgr_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -I. -Itests/fakes/ipc_host -idirafter libc/include \
	-Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_drvmgr.c "$BUILD_DIR/drvmgr_core_host.o" \
	kernel/device/device.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/syscall/errno.c -o "$BUILD_DIR/test_drvmgr"

# Test 37: Driver SDK, IRQ, DMA & MMIO (compiles the real libc/src/driver_sdk.c
# directly against the real kernel/device/device.c, kernel/mm/shmem.c,
# kernel/object/object.c, kernel/mm/vma.c, kernel/time/time_math.c and
# kernel/syscall/errno.c).  Exercises shared-IRQ refcounting/silencing,
# storm-masking + ack, blocking pthread irq_wait/timeout/revoke, device-scoped
# DMA quotas, clean quiesced free vs unquiesced IOMMU-less quarantine,
# explicit device_mmio_unmap and bounds-checked Driver SDK MMIO/PIO/DMA/IRQ API.
echo "  Building test_driver_sdk..."
clang -O2 -Wall -Wextra -std=c11 -I. -idirafter libc/include \
	-include tests/fakes/driver_sdk_host.h \
	-c libc/src/driver_sdk.c -o "$BUILD_DIR/driver_sdk_host.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -I. -Itests/fakes/ipc_host -idirafter libc/include \
	-Itests/fakes -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_driver_sdk.c "$BUILD_DIR/driver_sdk_host.o" \
	kernel/device/device.c kernel/mm/shmem.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_driver_sdk"

# Test 38: Unified Input Event Subsystem (compiles the real kernel/input/input.c,
# kernel/input/ps2_scancode.c, kernel/input/keymap.c, kernel/time/time_math.c
# and libc/src/keymap.c).  Proves PS/2 Set-1 and VirtIO-Input emit identical
# canonical mupix_input_event_t events and verifies userspace layout switching
# (us, trq Turkish Q UTF-8 + AltGr, de QWERTZ), blocking pthread read/timeout,
# poll-hook delivery, ring wrap, and emergency fallback non-stealing.
echo "  Building test_input_unified..."
clang -O2 -Wall -Wextra -std=c11 -I. -idirafter libc/include \
	-c libc/src/keymap.c -o "$BUILD_DIR/user_keymap_host.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -I. -Itests/fakes/ipc_host -idirafter libc/include \
	-Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_input_unified.c "$BUILD_DIR/user_keymap_host.o" \
	kernel/input/input.c kernel/input/ps2_scancode.c \
	kernel/input/keymap.c kernel/time/time_math.c \
	-o "$BUILD_DIR/test_input_unified"

# Test 39: Standalone VirtIO Block driver integration (MUPIX 0.7-H).
# Compiles the REAL drivers/virtio_blk/virtio_blk_core.c (strictly against
# public libc/include, ZERO kernel headers!), REAL libc/src/driver_sdk.c,
# REAL user/drvmgr/drvmgr_core.c, REAL kernel/device/device.c, and REAL
# kernel/mm/shmem.c.  Drives 4 virtual VirtIO Block disks (MMIO v2, MMIO v1,
# PCI legacy PIO, PCI modern MMIO) with concurrent dual-disk pthread I/O,
# graceful stop/quiesce/rebind persistence, RO + partial-init rollback, and
# crash-quarantine isolation.
echo "  Building test_virtio_blk_drv..."
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/virtio_blk -idirafter libc/include \
	-c drivers/virtio_blk/virtio_blk_core.c -o "$BUILD_DIR/vblk_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -I. -idirafter libc/include \
	-include tests/fakes/driver_sdk_host.h \
	-Dmupix_drv_mmio_read8=sdk_real_mmio_read8 \
	-Dmupix_drv_mmio_read16=sdk_real_mmio_read16 \
	-Dmupix_drv_mmio_read32=sdk_real_mmio_read32 \
	-Dmupix_drv_mmio_write8=sdk_real_mmio_write8 \
	-Dmupix_drv_mmio_write16=sdk_real_mmio_write16 \
	-Dmupix_drv_mmio_write32=sdk_real_mmio_write32 \
	-c libc/src/driver_sdk.c -o "$BUILD_DIR/vblk_sdk_host.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -DTEST_WIDE_PMM -idirafter libc/include \
	-I. -Itests/fakes/ipc_host -Itests/fakes -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_virtio_blk_drv.c \
	"$BUILD_DIR/vblk_core_host.o" "$BUILD_DIR/vblk_sdk_host.o" \
	"$BUILD_DIR/drvmgr_core_host.o" \
	kernel/device/device.c kernel/mm/shmem.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_virtio_blk_drv"

# Test 40: Hotplug & Driver Recovery end-to-end integration (MUPIX 0.7-I).
# Compiles and links the REAL kernel IPC v2, Object/Service Manager, Dynamic
# Device Manager, SHM/DMA/VMA, Driver Manager, Driver SDK, and VirtIO Block
# core together under real multi-threaded pthreads.  Proves cross-process MMIO
# revocation + TOCTOU safety, immediate -EPIPE client wakeup on driver death,
# sibling disk isolation, reversed handle-slot quarantine, slot reuse at
# dev_gen+1, stale handle/owner_gen rejection, shared-IRQ drain, and zero leaks.
echo "  Building test_hotplug_recovery..."
clang -O2 -Wall -Wextra -std=c11 -pthread -DTEST_WIDE_PMM -idirafter libc/include \
	-I. -Itests/fakes/ipc_host -Itests/fakes -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_hotplug_recovery.c \
	"$BUILD_DIR/vblk_core_host.o" "$BUILD_DIR/vblk_sdk_host.o" \
	"$BUILD_DIR/drvmgr_core_host.o" \
	kernel/ipc/ipc.c kernel/object/object.c kernel/security/cred.c libc/src/security.c "$BUILD_DIR/registry.o" \
	kernel/device/device.c kernel/mm/shmem.c kernel/mm/vma.c \
	kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_hotplug_recovery"

# Test 41: ACPI MCFG (PCIe ECAM) table parser (MUPIX 0.8-A).
# Compiles the real kernel/acpi/acpi_mcfg.c directly with zero arch deps.
echo "  Building test_acpi_mcfg..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_acpi_mcfg.c kernel/acpi/acpi_mcfg.c \
	-o "$BUILD_DIR/test_acpi_mcfg"

# Test 42: Standalone modular NVMe 1.4/2.0 driver integration (MUPIX 0.8-A).
# Compiles the REAL drivers/nvme/nvme_core.c (strictly public libc/include,
# ZERO kernel headers!), REAL libc/src/driver_sdk.c, REAL drvmgr_core.c, and
# REAL kernel/device/device.c + shmem.c + object.c + vma.c against a full
# simulated NVMe 1.4 controller (64-bit BARs, DSTRD, MDTS, PRP1/PRP2/PRP-list,
# 512B & 4Kn namespaces, MSI IRQs, dual concurrent controllers, quarantine,
# timeout isolation, CSTS.CFS, and CID mismatch).
echo "  Building test_nvme_drv..."
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/nvme -idirafter libc/include \
	-DNVME_RESET_POLL_ITERS=2000u -DNVME_CMD_POLL_ITERS=2000u -DNVME_MAX_IRQ_WAITS=8u \
	-c drivers/nvme/nvme_core.c -o "$BUILD_DIR/nvme_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -DTEST_WIDE_PMM -idirafter libc/include \
	-I. -Itests/fakes/ipc_host -Itests/fakes -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_nvme_drv.c \
	"$BUILD_DIR/nvme_core_host.o" "$BUILD_DIR/vblk_sdk_host.o" \
	"$BUILD_DIR/drvmgr_core_host.o" \
	kernel/device/device.c kernel/mm/shmem.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_nvme_drv"

# Test 43: Standalone modular xHCI 1.1/1.2 & USB Core integration (MUPIX 0.8-B).
# Compiles the REAL drivers/xhci/xhci_core.c (strictly public libc/include,
# ZERO kernel headers!), REAL libc/src/usb_core.c, REAL driver_sdk.c,
# REAL drvmgr_core.c, and REAL kernel/device/device.c + shmem.c + object.c + vma.c.
echo "  Building test_xhci_drv..."
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/xhci -idirafter libc/include \
	-DXHCI_POLL_ITERS=2000u -DXHCI_MAX_IRQ_WAITS=8u \
	-c drivers/xhci/xhci_core.c -o "$BUILD_DIR/xhci_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -DUSB_CORE_HOST_PURE -I. -idirafter libc/include \
	-c libc/src/usb_core.c -o "$BUILD_DIR/usb_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -DTEST_WIDE_PMM -idirafter libc/include \
	-I. -Itests/fakes/ipc_host -Itests/fakes -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_xhci_drv.c \
	"$BUILD_DIR/xhci_core_host.o" "$BUILD_DIR/usb_core_host.o" \
	"$BUILD_DIR/vblk_sdk_host.o" "$BUILD_DIR/drvmgr_core_host.o" \
	kernel/device/device.c kernel/mm/shmem.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_xhci_drv"

# Test 44: Standalone USB HID (Keyboard/Mouse) & Mass Storage (BBB/SCSI) (MUPIX 0.8-C).
# Compiles the REAL drivers/usb_hid/usb_hid_core.c, REAL drivers/usb_msc/usb_msc_core.c,
# REAL drivers/xhci/xhci_core.c, REAL libc/src/usb_core.c, and REAL libc/src/keymap.c
# end-to-end against a simulated xHCI controller with live HID + SCSI-BBB devices.
echo "  Building test_usb_classes..."
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/usb_hid -idirafter libc/include \
	-c drivers/usb_hid/usb_hid_core.c -o "$BUILD_DIR/usb_hid_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/usb_msc -idirafter libc/include \
	-c drivers/usb_msc/usb_msc_core.c -o "$BUILD_DIR/usb_msc_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -DTEST_WIDE_PMM -idirafter libc/include \
	-I. -Itests/fakes/ipc_host -Itests/fakes -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_usb_classes.c \
	"$BUILD_DIR/usb_hid_core_host.o" "$BUILD_DIR/usb_msc_core_host.o" \
	"$BUILD_DIR/xhci_core_host.o" "$BUILD_DIR/usb_core_host.o" \
	"$BUILD_DIR/user_keymap_host.o" "$BUILD_DIR/vblk_sdk_host.o" \
	kernel/device/device.c kernel/mm/shmem.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_usb_classes"

# Test 45: Standalone AHCI/SATA, Intel e1000/e1000e & Intel HDA Audio (MUPIX 0.8-D).
# Compiles the REAL drivers/ahci/ahci_core.c, drivers/e1000/e1000_core.c and
# drivers/hda/hda_core.c (strictly public libc/include, ZERO kernel headers!),
# REAL libc/src/driver_sdk.c, REAL user/drvmgr/drvmgr_core.c, and REAL
# kernel/device/device.c + shmem.c + object.c + vma.c against full simulated
# AHCI 1.3.1, Intel e1000/e1000e, and Intel HDA 1.0a hardware controllers.
echo "  Building test_hw_08d..."
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/ahci -idirafter libc/include \
	-DAHCI_POLL_ITERS=2000u \
	-c drivers/ahci/ahci_core.c -o "$BUILD_DIR/ahci_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/e1000 -idirafter libc/include \
	-DE1000_POLL_ITERS=2000u \
	-c drivers/e1000/e1000_core.c -o "$BUILD_DIR/e1000_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/hda -idirafter libc/include \
	-DHDA_POLL_ITERS=2000u \
	-c drivers/hda/hda_core.c -o "$BUILD_DIR/hda_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -pthread -DTEST_WIDE_PMM -idirafter libc/include \
	-I. -Itests -Itests/fakes/ipc_host -Itests/fakes \
	-Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_hw_08d.c tests/faultinject/fi.c \
	"$BUILD_DIR/ahci_core_host.o" "$BUILD_DIR/e1000_core_host.o" \
	"$BUILD_DIR/hda_core_host.o" "$BUILD_DIR/vblk_sdk_host.o" \
	"$BUILD_DIR/drvmgr_core_host.o" \
	kernel/device/device.c kernel/mm/shmem.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_hw_08d"

# Test 46: Syscall table dispatch & usercopy regression (MUPIX 0.9-B).
# Compiles the REAL kernel/syscall/syscall.c and kernel/syscall/usercopy.c
# directly to lock all 108 ABI slots (0..107), detect shifted/missing/duplicate
# entries, verify -ENOSYS for 0/82/>=108, check 6-arg forwarding and
# need_resched -> sched_schedule(), and verify usercopy bounds/fault safety.
echo "  Building test_syscall_dispatch..."
clang -O2 -Wall -Wextra -std=c11 -idirafter libc/include \
	-I. -Itests/fakes/syscall_host -Itests/fakes/ipc_host -Ilibs -Ikernel/include \
	-idirafter libc/include \
	tests/test_syscall_dispatch.c \
	kernel/syscall/syscall.c kernel/syscall/usercopy.c \
	-o "$BUILD_DIR/test_syscall_dispatch"

# Test 52: Userspace network stack, scoped PCI read, and VirtIO-Net driver (MUPIX 0.9-D).
echo "  Building test_userspace_net..."
clang -O2 -Wall -Wextra -std=c11 -I. -Idrivers/virtio_net -idirafter libc/include \
	-DVNET_RESET_POLL_LIMIT=100u -DVNET_TX_POLL_LIMIT=2000u \
	-c drivers/virtio_net/virtio_net_core.c -o "$BUILD_DIR/vnet_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -I. -idirafter libc/include \
	-include tests/fakes/driver_sdk_host.h \
	-Dmupix_drv_mmio_read8=sdk_real_mmio_read8 \
	-Dmupix_drv_mmio_read16=sdk_real_mmio_read16 \
	-Dmupix_drv_mmio_read32=sdk_real_mmio_read32 \
	-Dmupix_drv_mmio_write8=sdk_real_mmio_write8 \
	-Dmupix_drv_mmio_write16=sdk_real_mmio_write16 \
	-Dmupix_drv_mmio_write32=sdk_real_mmio_write32 \
	-Dmupix_drv_dma_alloc=sdk_real_dma_alloc \
	-Dmupix_drv_dma_free=sdk_real_dma_free \
	-c libc/src/driver_sdk.c -o "$BUILD_DIR/vnet_sdk_host.o"
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -idirafter libc/include \
	-c user/netsrv/netsrv_core.c -o "$BUILD_DIR/netsrv_core_host.o"
clang -O2 -Wall -Wextra -std=c11 -DMUPIX_NETCLIENT_HOST_TEST -I. -idirafter libc/include \
	-c libc/src/netclient.c -o "$BUILD_DIR/netclient_host.o"
clang -O2 -Wall -Wextra -std=c11 -DTEST_WIDE_PMM -idirafter libc/include \
	-I. -Itests/fakes/ipc_host -Itests/fakes -Ilibs -Ikernel/include -idirafter libc/include \
	tests/test_userspace_net.c \
	"$BUILD_DIR/vnet_core_host.o" "$BUILD_DIR/vnet_sdk_host.o" \
	"$BUILD_DIR/netsrv_core_host.o" "$BUILD_DIR/netclient_host.o" \
	libs/libnet/net.c libs/libnet/ethernet.c libs/libnet/arp.c \
	libs/libnet/ipv4.c libs/libnet/icmp.c libs/libnet/udp.c \
	libs/libnet/tcp.c libs/libnet/dns.c \
	kernel/device/device.c kernel/mm/shmem.c kernel/object/object.c kernel/security/cred.c libc/src/security.c \
	kernel/mm/vma.c kernel/time/time_math.c kernel/syscall/errno.c \
	-o "$BUILD_DIR/test_userspace_net"

# Test 53: libtty termios core (plan 00 T1).  Compiles the real libtty
# sources against the in-tree headers only (-nostdinc keeps the host's
# <termios.h> out of the way); the host libc still supplies printf/memcpy
# at link time.  Covers defaults, flag round-trip, EINVAL for unsupported
# bits, TCSANOW/TCSADRAIN/TCSAFLUSH and speed storage.
echo "  Building test_termios..."
clang -O2 -Wall -Wextra -std=c11 -nostdinc -idirafter libc/include \
	-Ilibs/libtty/include -Ilibc/include \
	tests/test_termios.c libs/libtty/src/termios.c libs/libtty/src/tty.c \
	libs/libtty/src/ldisc.c libs/libtty/src/vt.c libs/libtty/src/keys.c \
	-o "$BUILD_DIR/test_termios"

# Test 54: libtty line discipline (plan 00 T2).  Compiles the real libtty
# sources against the in-tree headers only (-nostdinc).  Covers canonical
# editing (EOF/erase/kill/werase/reprint/lnext/VEOL), iflag translation,
# ECHO*, ISIG through the signal hook, IXON/IXOFF, queue overflow and raw
# VMIN/VTIME against a fake clock.
echo "  Building test_ldisc..."
clang -O2 -Wall -Wextra -std=c11 -nostdinc -idirafter libc/include \
	-Ilibs/libtty/include -Ilibc/include \
	tests/test_ldisc.c libs/libtty/src/termios.c libs/libtty/src/tty.c \
	libs/libtty/src/ldisc.c libs/libtty/src/vt.c libs/libtty/src/keys.c \
	-o "$BUILD_DIR/test_ldisc"

# Test 55: libtty ANSI/VT100 screen model (plan 00 T3).  Compiles the real
# libtty sources against the in-tree headers only (-nostdinc).  Golden cell
# matrices for printing/wrap, controls, scrolling, CSI cursor movement,
# ED/EL, SGR, save/restore and ?25 visibility; malformed or incomplete
# sequences never leak to the screen; OPOST/ONLCR/OCRNL/ONOCR/ONLRET matrix;
# screen resize and lifetime.
echo "  Building test_vt100..."
clang -O2 -Wall -Wextra -std=c11 -nostdinc -idirafter libc/include \
	-Ilibs/libtty/include -Ilibc/include \
	tests/test_vt100.c libs/libtty/src/termios.c libs/libtty/src/tty.c \
	libs/libtty/src/ldisc.c libs/libtty/src/vt.c libs/libtty/src/keys.c \
	-o "$BUILD_DIR/test_vt100"

# Test 56: libtty key decoding, winsize and poll wakeups (plan 00 T4).
# Compiles the real libtty sources against the in-tree headers only
# (-nostdinc).  Covers every normalized key and its ESC/CSI/SS3 sequence,
# split input across reads, the 50 ms ESC boundary against a fake clock,
# ordinary ESC and unknown/broken sequences without byte loss,
# TIOCGWINSZ/TIOCSWINSZ, SIGWINCH on a real change only, and waiter
# wakeups on input and resize.
echo "  Building test_keys..."
clang -O2 -Wall -Wextra -std=c11 -nostdinc -idirafter libc/include \
	-Ilibs/libtty/include -Ilibc/include \
	tests/test_keys.c libs/libtty/src/termios.c libs/libtty/src/tty.c \
	libs/libtty/src/ldisc.c libs/libtty/src/vt.c libs/libtty/src/keys.c \
	-o "$BUILD_DIR/test_keys"

# Test 57: console control protocol (plan 00 T5).  Compiles the shared
# <console.h> protocol header with the real libtty and simulates the consrv
# control handler: ABI constants, request/reply encoding and every
# operation applied to a tty instance.
echo "  Building test_console_proto..."
clang -O2 -Wall -Wextra -std=c11 -nostdinc -idirafter libc/include \
	-Ilibs/libtty/include -Ilibc/include \
	tests/test_console_proto.c libs/libtty/src/termios.c libs/libtty/src/tty.c \
	libs/libtty/src/ldisc.c libs/libtty/src/vt.c libs/libtty/src/keys.c \
	-o "$BUILD_DIR/test_console_proto"

# Test 57b: shared console control server (libs/libconsole/src/ctl.c).  The
# one implementation linked by consrv and dispsrv: payload sizes, group
# validation, every operation on a real tty and the session defaults.
echo "  Building test_console_ctl..."
clang -O2 -Wall -Wextra -std=c11 -nostdinc -DCONSOLE_CTL_HOST_TEST -idirafter libc/include \
	-Ilibs/libtty/include -Ilibs/libconsole/include -Ilibc/include \
	tests/test_console_ctl.c libs/libconsole/src/ctl.c \
	libs/libtty/src/termios.c libs/libtty/src/tty.c \
	libs/libtty/src/ldisc.c libs/libtty/src/vt.c libs/libtty/src/keys.c \
	-o "$BUILD_DIR/test_console_ctl"

# Test 58: shell history module (plan 00 H1/H2).  Compiles the real
# user/shell/history.c against the host file API.  HISTORY_HOST_TEST
# enables rename-based rotation (the MUPIX ABI has no rename yet); the
# host openat() mode argument is what creates the file 0600.  Covers
# loading the last records from the file end, the empty/consecutive-
# duplicate filter, permissions, a two-process O_APPEND race, rotation
# past the size bound and the default $HOME path.
echo "  Building test_shell_history..."
clang -O2 -Wall -Wextra -std=c11 -D_DEFAULT_SOURCE -DHISTORY_HOST_TEST -idirafter libc/include \
	-I. -Iuser/shell tests/test_shell_history.c user/shell/history.c \
	-o "$BUILD_DIR/test_shell_history"

# Test 59: history expansion (plan 00 H3).  Same real source: every
# reference form, word designators, quoting/escaping rules and failed
# expansions.
echo "  Building test_history_expand..."
clang -O2 -Wall -Wextra -std=c11 -D_DEFAULT_SOURCE -DHISTORY_HOST_TEST -idirafter libc/include \
	-I. -Iuser/shell tests/test_history_expand.c user/shell/history.c \
	-o "$BUILD_DIR/test_history_expand"

# Test 60: shell line editor (plan 00 H2/H4/H5).  Compiles the real
# user/shell/line.c with the host directory API compiled out
# (LINE_EDIT_HOST_TEST) and the H1 history module for Up/Down.  Scripted
# key sequences are replayed into a small screen model: the whole H4 key
# table, Home/End in CSI/SS3/"~" form, the kill ring and consecutive-kill
# merging, Ctrl-C cancellation, Ctrl-Z forwarding, history browsing,
# winsize-aware wrapping/redraw and the buffer bound.
echo "  Building test_line_edit..."
clang -O2 -Wall -Wextra -std=c11 -D_DEFAULT_SOURCE -DLINE_EDIT_HOST_TEST -idirafter libc/include \
	-I. -Iuser/shell tests/test_line_edit.c user/shell/line.c \
	user/shell/history.c -o "$BUILD_DIR/test_line_edit"

# Test 61: shell job table (plan 00 H7).  Compiles the real
# user/shell/jobs.c: pure bookkeeping, so no pty or process is needed.
echo "  Building test_shell_jobs..."
clang -O2 -Wall -Wextra -std=c11 -I. -Iuser/shell -idirafter libc/include \
	tests/test_shell_jobs.c user/shell/jobs.c -o "$BUILD_DIR/test_shell_jobs"

# Test 62: kernel log ring (plan 00 L1).  Compiles the real
# kernel/utility/klog.c against host pthreads: wrap-around eviction keeps
# whole records only, the dropped counter matches, the seq cursor never
# repeats a record, a too-small buffer skips but advances, and a
# concurrent writer/reader never observes a half record.
echo "  Building test_klog_ring..."
clang -O2 -Wall -Wextra -std=c11 -pthread -I. -Ilibs -Ikernel/include -idirafter libc/include \
	-Iarch/i386/include -idirafter libc/include tests/test_klog_ring.c \
	kernel/utility/klog.c -o "$BUILD_DIR/test_klog_ring"

# Test 63: logging protocol and liblog pure helpers (plan 00 L2).  Compiles
# the real libs/liblog/proto.c against libc/include/log.h: struct
# sizes/offsets, record framing/validation, message and component
# truncation, filter encoding/matching/authority, event space and privacy
# redaction.
echo "  Building test_log_proto..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ilibc/include -Ilibs/liblog/include \
	tests/test_log_proto.c libs/liblog/proto.c -o "$BUILD_DIR/test_log_proto"

# Test 63b: logd file storage (plan 00 L4/L7/L8).  Compiles the real
# user/logd/logd_store.c against the host POSIX layer and a scratch
# directory: attach/detach, the durable cursor across re-attach, 4 x 1 MiB
# rotation and degradation on a non-directory descriptor.
echo "  Building test_log_store..."
clang -O2 -Wall -Wextra -std=c11 -D_DEFAULT_SOURCE -I. -Iuser/logd -idirafter libc/include \
	-Ilibs/liblog/include -idirafter libc/include \
	tests/test_log_store.c user/logd/logd_store.c user/logd/logd_ring.c \
	libs/liblog/proto.c -o "$BUILD_DIR/test_log_store"

# Test 64: credentials and kstat counters (Auth-A A2).  Compiles the real
# kernel/security/cred.c and kernel/utility/kstat.c; the quarantining
# allocator keeps freed creds readable so the double-put poison check is
# exercised, and current_proc() is backed by one static process.
echo "  Building test_cred..."
clang -O2 -Wall -Wextra -std=c11 -pthread -I. -Ilibs -Ikernel/include -idirafter libc/include \
	-Iarch/i386/include -idirafter libc/include \
	tests/test_cred.c kernel/security/cred.c kernel/utility/kstat.c \
	-o "$BUILD_DIR/test_cred"

# Test 64b: init service/device policy parser (Auth-A A10).  Compiles the
# real user/init/policy.c; pure string processing over the shared cred.h.
echo "  Building test_init_policy..."
clang -O2 -Wall -Wextra -std=c11 -I. -Iuser/init -idirafter libc/include \
	tests/test_init_policy.c user/init/policy.c libc/src/ids.c \
	-o "$BUILD_DIR/test_init_policy"

# Test 64c: init root selection from boot arguments (plan 0.10-03 B6).
# Compiles the real user/init/rootmount.c with the runtime state machine
# compiled out; parsing, B8 defaults and selector matching are checked.
echo "  Building test_rootmount..."
clang -O2 -Wall -Wextra -std=c11 -DROOTMOUNT_HOST_TEST -I. -Iuser/init -idirafter libc/include \
	tests/test_rootmount.c user/init/rootmount.c \
	-o "$BUILD_DIR/test_rootmount"

# Test 65: object security and ACLs (Auth-A A4).  Compiles the real
# libc/src/security.c with MUPIX_KERNEL so the acl_live kstat counter is
# exercised; the test provides kmalloc/kfree.
echo "  Building test_acl..."
clang -O2 -Wall -Wextra -std=c11 -DMUPIX_KERNEL=1 -I. -Ilibs -idirafter libc/include \
	-Ikernel/include -Iarch/i386/include -idirafter libc/include \
	tests/test_acl.c libc/src/security.c kernel/utility/kstat.c \
	-o "$BUILD_DIR/test_acl"

# Test 66: security_check truth table (Auth-A A5).  Replays every vector
# generated by the independent Python model (tests/gen_secheck_vectors.py)
# through the real libc/src/security.c.
echo "  Building test_secheck..."
clang -O2 -Wall -Wextra -std=c11 -I. -Ilibs -Ikernel/include -idirafter libc/include \
	-Iarch/i386/include -idirafter libc/include \
	tests/test_secheck.c libc/src/security.c -o "$BUILD_DIR/test_secheck"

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

run_test "Repository source statistics" tests/test_kloc.py
run_test "MUPIXFS" "$BUILD_DIR/test_mupixfs"
run_test "ELF32" "$BUILD_DIR/test_elf"
run_test "libc string" "$BUILD_DIR/test_libc_string"
run_test "PMM" "$BUILD_DIR/test_pmm"
if [[ $(getconf LONG_BIT) == 64 ]]; then
	run_test "PMM (64-bit sparse map)" "$BUILD_DIR/test_pmm_wide"
fi
if [[ $(uname -sm) == "Linux x86_64" ]]; then
	run_test "AMD64 usercopy" "$BUILD_DIR/test_amd64_usercopy"
fi
run_test "kmalloc" "$BUILD_DIR/test_kmalloc"
run_test "Object manager" "$BUILD_DIR/test_object"
run_test "Block layer" "$BUILD_DIR/test_block"
run_test "FAT32" "$BUILD_DIR/test_fat32"
run_test "FAT32 boot-sector probe (B5)" "$BUILD_DIR/test_fsprobe"
run_test "VFS" "$BUILD_DIR/test_vfs"
run_test "VFS mount tree (V1)" "$BUILD_DIR/test_mount"
run_test "sys_query ABI and policy (V6)" "$BUILD_DIR/test_query"
run_test "VFS provider framework (V2)" "$BUILD_DIR/test_provider"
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
run_test "signal core" "$BUILD_DIR/test_signal_core"
run_test "signal frame" "$BUILD_DIR/test_signal_frame"
run_test "time helpers" "$BUILD_DIR/test_time"
run_test "network stack" "$BUILD_DIR/test_net"
run_test "input keymap" "$BUILD_DIR/test_input"
run_test "partition scanner" "$BUILD_DIR/test_partition"
run_test "device helpers" "$BUILD_DIR/test_device"
run_test "Userspace filesystem stack (0.9-C)" "$BUILD_DIR/test_userspace_fs"
run_test "comm names" "$BUILD_DIR/test_comm"
run_test "stdio line buffering" "$BUILD_DIR/test_stdio"
run_test "memmap merge" "$BUILD_DIR/test_memmap"
run_test "boot argument parser (B1)" "$BUILD_DIR/test_bootargs"
run_test "libc heap" "$BUILD_DIR/test_libc_heap"
run_test "IPC v2" "$BUILD_DIR/test_ipc_v2"
run_test "Service manager" "$BUILD_DIR/test_svcmgr"
run_test "Shutdown coordinator (B6d)" "$BUILD_DIR/test_shutdown"
run_test "Dynamic Device Manager" "$BUILD_DIR/test_device_mgr"
run_test "Driver Manager" "$BUILD_DIR/test_drvmgr"
run_test "Driver SDK / IRQ / DMA / MMIO" "$BUILD_DIR/test_driver_sdk"
run_test "Unified Input Event Subsystem" "$BUILD_DIR/test_input_unified"
run_test "Standalone VirtIO Block Driver" "$BUILD_DIR/test_virtio_blk_drv"
run_test "Hotplug & Driver Recovery (0.7-I)" "$BUILD_DIR/test_hotplug_recovery"
run_test "ACPI MCFG" "$BUILD_DIR/test_acpi_mcfg"
run_test "Standalone NVMe Driver (0.8-A)" "$BUILD_DIR/test_nvme_drv"
run_test "Standalone xHCI & USB Core (0.8-B)" "$BUILD_DIR/test_xhci_drv"
run_test "USB HID & Mass Storage (0.8-C)" "$BUILD_DIR/test_usb_classes"
run_test "AHCI / e1000 / Intel HDA (0.8-D)" "$BUILD_DIR/test_hw_08d"
run_test "Syscall dispatch & usercopy (0.9-B)" "$BUILD_DIR/test_syscall_dispatch"
run_test "Userspace network stack & scoped PCI (0.9-D)" "$BUILD_DIR/test_userspace_net"
run_test "libtty termios (T1)" "$BUILD_DIR/test_termios"
run_test "libtty line discipline (T2)" "$BUILD_DIR/test_ldisc"
run_test "libtty ANSI/VT100 screen (T3)" "$BUILD_DIR/test_vt100"
run_test "libtty keys/winsize/poll (T4)" "$BUILD_DIR/test_keys"
run_test "console control protocol (T5)" "$BUILD_DIR/test_console_proto"
run_test "console control server (T5)" "$BUILD_DIR/test_console_ctl"
run_test "shell history file (H1/H2)" "$BUILD_DIR/test_shell_history"
run_test "history expansion (H3)" "$BUILD_DIR/test_history_expand"
run_test "shell line editor (H2/H4)" "$BUILD_DIR/test_line_edit"
run_test "shell job table (H7)" "$BUILD_DIR/test_shell_jobs"
run_test "kernel log ring (L1)" "$BUILD_DIR/test_klog_ring"
run_test "logging protocol / liblog (L2)" "$BUILD_DIR/test_log_proto"
run_test "logd file storage (L4)" "$BUILD_DIR/test_log_store"
run_test "credentials / kstat (A2)" "$BUILD_DIR/test_cred"
run_test "init policy parser (A10)" "$BUILD_DIR/test_init_policy"
run_test "init root selection (B6)" "$BUILD_DIR/test_rootmount"
run_test "object security / ACL (A4)" "$BUILD_DIR/test_acl"
run_test "security_check vectors (A5)" "$BUILD_DIR/test_secheck"
run_test "security vector freshness (A5)" tests/test_secheck_vectors.py
run_test "no-secret-log gate (L13)" scripts/no-secret-log.sh
run_test "no-second-ldisc gate (T1)" scripts/no-second-ldisc.sh
run_test "no-stubs gate (A11)" scripts/no-stubs.sh
run_test "no-stubs gate self-test (A11)" tests/test_no_stubs.sh
run_test "no-uid0 gate (A7)" scripts/no-uid0.sh
run_test "no-direct-power gate (B6d)" scripts/no-direct-power.sh
run_test "no-uid0 gate self-test (A0)" tests/test_no_uid0.sh
run_test "ABI doc sync gate (A11)" scripts/abi-doc-sync.sh

echo ""
echo "================"
if [ $FAILED -eq 0 ]; then
    echo "All tests PASSED"
    exit 0
else
    echo "Some tests FAILED"
    exit 1
fi
